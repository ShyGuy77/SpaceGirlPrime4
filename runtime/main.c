// LAS Recomp entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "game_addresses.h"
#include "gamelib.h"
#include "paths.h"
#include "settings.h"
#include "hle.h"
#include "kernel.h"
#include "rando.h"
#include "platform.h"
#include "gamebuild.h"  // (gamelib_old_cpu)
#include "savewatch.h"  // custom: rolling copies of completed disk saves
#include <stdio.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

const char *g_romfs_dir;

// The player's machine at the top of the log: what a slow or broken run report needs first (the CPU runs the
// recompiled game code; the GPU line comes from runtime/nvn/vulkan/device.c). No user or machine names, no paths.
static void cpu_name(char *buf, size_t size) {
    snprintf(buf, size, "unknown CPU");
#if defined(__x86_64__) || defined(__i386__)
    unsigned r[12], top = __get_cpuid_max(0x80000000, NULL);
    if (top >= 0x80000004) {
        for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &r[4 * i], &r[4 * i + 1], &r[4 * i + 2], &r[4 * i + 3]);
        char s[49];
        memcpy(s, r, 48);
        s[48] = 0;
        char *p = s;
        while (*p == ' ') p++;
        snprintf(buf, size, "%s", p);
    }
#elif defined(__APPLE__)
    size_t n = size;
    if (sysctlbyname("machdep.cpu.brand_string", buf, &n, NULL, 0) != 0) snprintf(buf, size, "Apple CPU");
#else
    FILE *f = fopen("/proc/cpuinfo", "r");
    char line[256];
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "model name", 10) || !strncmp(line, "Model", 5)) {
            char *v = strchr(line, ':');
            if (v) { v += 1 + (v[1] == ' '); v[strcspn(v, "\n")] = 0; snprintf(buf, size, "%s", v); break; }
        }
    if (f) fclose(f);
#endif
}
// MP4-UI-02 / REL-01D: mp4-game.txt in the data root, written by the launcher's Prepare (tools/mp4inspect/mp4_prepare.py):
// line 1 the game folder (exefs/ + romfs.bin), line 2 the game DLL. Relative paths resolve against rt_data_root() so
// moving or renaming a standalone installation works seamlessly. Legacy absolute paths (REL-01C) or a missing pointer
// file inside a standalone installation (prepare/manifest.json present) are auto-healed when verified files exist locally.
static bool mp4_root_is_update(const char *root);
extern bool gamelib_dll_matches(const char *lib, const char *game_dir);  // runtime/gamelib.c

static bool mp4_path_is_abs(const char *p) {
    if (!p || !*p) return false;
    if (p[0] == '/' || p[0] == '\\') return true;
    return ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':';
}

static bool mp4_file_exists_plain(const char *p) {
    FILE *f = p && *p ? fopen(p, "rb") : NULL;
    if (!f) return false;
    fclose(f);
    return true;
}

static void mp4_resolve_rel(const char *raw, char *out, size_t cap) {
    if (mp4_path_is_abs(raw)) {
        snprintf(out, cap, "%s", raw);
        return;
    }
    const char *base = rt_data_root();
    if (base && *base) snprintf(out, cap, "%s/%s", base, raw);
    else snprintf(out, cap, "%s", raw);
}

static const char *mp4_prepare_suffix(const char *p) {
    if (!p) return NULL;
    for (const char *s = p; *s; ++s) {
        if ((s == p || s[-1] == '/' || s[-1] == '\\') &&
            (strncmp(s, "prepare/", 8) == 0 || strncmp(s, "prepare\\", 8) == 0))
            return s;
    }
    return NULL;
}

static void mp4_write_rel_pointer(const char *rel_game, const char *rel_dll) {
    FILE *f = fopen("mp4-game.txt.pending", "wb");
    if (!f) return;
    bool ok = fprintf(f, "%s\n%s\n", rel_game, rel_dll) > 0 && fflush(f) == 0;
    ok &= fclose(f) == 0;
    if (!ok) { remove("mp4-game.txt.pending"); return; }
#ifdef _WIN32
    if (!MoveFileExA("mp4-game.txt.pending", "mp4-game.txt", MOVEFILE_REPLACE_EXISTING)) {
        remove("mp4-game.txt.pending");
    }
#else
    if (rename("mp4-game.txt.pending", "mp4-game.txt") != 0) remove("mp4-game.txt.pending");
#endif
}

static bool mp4_try_heal_standalone(const char *old_game, const char *old_dll,
                                    char *game, size_t game_size, char *dll, size_t dll_size) {
    if (!mp4_file_exists_plain("prepare/manifest.json")) return false;
    const char *cands[2][2] = {
        {"prepare/game", "prepare/build/lasgame-id1-rt-o1.dll"},
        {mp4_prepare_suffix(old_game), mp4_prepare_suffix(old_dll)},
    };
    for (int i = 0; i < 2; ++i) {
        if (!cands[i][0] || !cands[i][1]) continue;
        char rg[1100], rd[1100], norm_g[512], norm_d[512];
        snprintf(norm_g, sizeof norm_g, "%s", cands[i][0]);
        snprintf(norm_d, sizeof norm_d, "%s", cands[i][1]);
        for (char *p = norm_g; *p; ++p) if (*p == '\\') *p = '/';
        for (char *p = norm_d; *p; ++p) if (*p == '\\') *p = '/';
        mp4_resolve_rel(norm_g, rg, sizeof rg);
        mp4_resolve_rel(norm_d, rd, sizeof rd);
        if (mp4_root_is_update(rg) && gamelib_dll_matches(rd, rg)) {
            mp4_write_rel_pointer(norm_g, norm_d);
            fprintf(stderr, "[main] relocated installation auto-healed: mp4-game.txt -> %s / %s\n", norm_g, norm_d);
            snprintf(game, game_size, "%s", rg);
            snprintf(dll, dll_size, "%s", rd);
            return true;
        }
    }
    return false;
}

bool mp4_game_pointer(char *game, size_t game_size, char *dll, size_t dll_size) {
    FILE *f = fopen("mp4-game.txt", "rb");
    char a[1100] = "", b[1100] = "";
    bool ok = false;
    if (f) {
        ok = fgets(a, sizeof a, f) && fgets(b, sizeof b, f);
        fclose(f);
        a[strcspn(a, "\r\n")] = 0, b[strcspn(b, "\r\n")] = 0;
    }
    if (ok && *a && *b) {
        char rg[1100], rd[1100];
        mp4_resolve_rel(a, rg, sizeof rg);
        mp4_resolve_rel(b, rd, sizeof rd);
        if (mp4_root_is_update(rg) && mp4_file_exists_plain(rd)) {
            snprintf(game, game_size, "%s", rg);
            snprintf(dll, dll_size, "%s", rd);
            return true;
        }
        if (mp4_try_heal_standalone(a, b, game, game_size, dll, dll_size)) return true;
        snprintf(game, game_size, "%s", rg);
        snprintf(dll, dll_size, "%s", rd);
        return true;
    }
    return mp4_try_heal_standalone(NULL, NULL, game, game_size, dll, dll_size);
}

static void mp4_setenv(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

// Metroid Prime 4 1.1.0 (exefs/main build 8275fbe1ec5191c2): the real boot (MP4_DEV_BOOT, game_addresses.c) and the
// game DLL Prepare built (LARECOMP_GAME_LIB), unless they were set already (the claude-dev scripts set both).
static bool mp4_root_is_update(const char *root) {
    static const uint8_t update[8] = {0x82, 0x75, 0xfb, 0xe1, 0xec, 0x51, 0x91, 0xc2};
    char mp[1100];
    uint8_t id[8] = {0};
    snprintf(mp, sizeof mp, "%s/exefs/main", root);
    FILE *f = fopen(mp, "rb");
    if (!f) return false;
    fseek(f, 0x40, SEEK_SET);
    bool ok = fread(id, 1, 8, f) == 8;
    fclose(f);
    return ok && !memcmp(id, update, 8);
}
static void mp4_boot_env(const char *root) {
    if (!mp4_root_is_update(root)) return;
    if (!getenv("MP4_DEV_BOOT")) mp4_setenv("MP4_DEV_BOOT", "1");
    char game[1100], dll[1100];
    if (!getenv("LARECOMP_GAME_LIB") && mp4_game_pointer(game, sizeof game, dll, sizeof dll)) {
        if (gamelib_dll_matches(dll, root)) {
            mp4_setenv("LARECOMP_GAME_LIB", dll);
        } else {
            FILE *f = fopen(dll, "rb");
            if (f) {
                fclose(f);
                fprintf(stderr, "[main] REJECTED mp4-game.txt game DLL (ABI/ID or program-file mismatch): %s (run Prepare)\n", rt_redact(dll));
            }
        }
    }
    fprintf(stderr, "[main] Metroid Prime 4 1.1.0: %s, game code %s\n", rt_redact(root),
            getenv("LARECOMP_GAME_LIB") ? rt_redact(getenv("LARECOMP_GAME_LIB")) : "(default places)");
}

static void log_system(void) {
    extern const char *rt_version(void);  // runtime/ui/launcher.mm
    char cpu[128], os[160];
    cpu_name(cpu, sizeof cpu);
    plat_os_name(os, sizeof os);
    char feat[96] = "";
#if defined(__x86_64__)
    snprintf(feat, sizeof feat, ", AVX2 %s FMA %s BMI2 %s -> game code for x86-64-%s",
             __builtin_cpu_supports("avx2") ? "yes" : "no", __builtin_cpu_supports("fma") ? "yes" : "no",
             __builtin_cpu_supports("bmi2") ? "yes" : "no", gamelib_old_cpu() ? "v2" : "v3");
#endif
    LOG("[system] MP4ReCOMP %s | %s | CPU: %s (%d threads%s) | RAM %d GB\n", rt_version(), os, cpu,
        SDL_GetNumLogicalCPUCores(), feat, (SDL_GetSystemRAM() + 512) / 1024);
#ifdef _WIN32
    plat_run_begin();
#endif
}

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
static void module_init(Cpu *c, Module *m) {
    {   extern void rt_watch_poll_start(void);  // (debug: dispatch.c, once the images are mapped)
        static bool once;
        if (!once) once = true, rt_watch_poll_start();
    }
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

static void rtld_init_sdk(Cpu *c) { module_init(c, &g_modules[1]); }
static void rtld_init_main(Cpu *c) {
    for (int i = 2; i < g_nmodules; i++) module_init(c, &g_modules[i]);
    module_init(c, &g_modules[0]);
}
static void rtld_fini(Cpu *c) { (void)c; LOG("nnMain returned\n"); }

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
// LARECOMP_REEXEC_FORCE=1 (test): the first process skips the reservation once and starts again, as when the range is
// taken (the new process has LARECOMP_REEXEC set and reserves normally).
#define REEXEC_FORCED "forced by LARECOMP_REEXEC_FORCE"
__attribute__((constructor(101))) static void reserve_guest_space(void) {
    const char *force = getenv("LARECOMP_REEXEC_FORCE");
    bool forced = force && *force && strcmp(force, "0") && !getenv("LARECOMP_REEXEC");
    if (forced) setenv("LARECOMP_REEXEC_WHY", REEXEC_FORCED, 1);
    else if (plat_reserve_guest(GUEST_LO, GUEST_HI)) return;
    else setenv("LARECOMP_REEXEC_WHY", "", 0);  // (the platform may have said what holds the range; else nothing more)
    const char *tries = getenv("LARECOMP_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, GUEST_HI);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("LARECOMP_REEXEC", buf, 1);
    plat_exec(NULL);
    perror("re-exec");
    exit(1);
}

// ------------------------------------------------------------------ boot / in-place reboot
// Switching seeds (or vanilla) and going back to the start screen reboot the game inside this process: the window,
// GPU device, settings and shader caches stay. rt_request_reboot (menu, any thread) makes ui_run return on the
// main thread, which then: stops every guest thread (kernel_stop_threads: each unwinds at its next svc / HLE call /
// wait), resets the renderer (textures, address-keyed caches) and all per-boot host state (RT_ON_RESET hooks:
// services, HLE features, seed data, audio), empties the kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
void rt_request_reboot(int kind) {
    LOG("[reboot] requested (%s)\n", kind == RT_REBOOT_TITLE ? "start screen" : "boot");
    g_reboot = kind;
}
int rt_reboot_requested(void) { return g_reboot; }

// LARECOMP_REBOOT_AT=<frame>:<seed | vanilla | title>[,...] (test): at that presented frame, switch to the seed /
// vanilla in place, or go back to the start screen (with LARECOMP_LAUNCHER_AUTOPLAY it plays the saved choice).
// Frames count on across reboots. Called by the presenter every frame.
void reboot_test_frame(uint64_t frame) {
    static const char *next;
    static int init;
    if (!init) { init = 1; next = getenv("LARECOMP_REBOOT_AT"); }
    long at;
    char what[128];
    if (!next || !*next || sscanf(next, "%ld:%127[^,]", &at, what) != 2 || (long)frame < at) return;
    next = strchr(next, ',');
    if (next) next++;
    if (!strcmp(what, "title")) { rt_request_reboot(RT_REBOOT_TITLE); return; }
    // (a test run: the next boot's seed without saving it - larecomp.ini is the player's choice)
    strlcpy(g_settings.rando_seed, strcmp(what, "vanilla") ? what : "", sizeof g_settings.rando_seed);
    unsetenv("LARECOMP_RANDO_SEED");
    rt_request_reboot(RT_REBOOT_GAME);
}

#ifdef __APPLE__
extern const ResetFn __start_resets[] __asm__("section$start$__DATA$__rt_reset");
extern const ResetFn __stop_resets[] __asm__("section$end$__DATA$__rt_reset");
#elif defined(__linux__)
extern const ResetFn __start_resets[], __stop_resets[];  // (ELF: defined by the linker)
#else
// PE/COFF: .rst$a < .rst$m (entries, hle.h) < .rst$z (the linker sorts by the text after '$')
__attribute__((section(".rst$a"), used)) static const ResetFn __start_resets[1];
__attribute__((section(".rst$z"), used)) static const ResetFn __stop_resets[1];
#endif

void backend_reset(void);             // renderer: GPU idle, game textures and address-keyed caches dropped
void backend_guest_memory_reset(void);  // renderer: guest memory was replaced (re-wrap the heap)
void backend_clear_window(void);      // a black frame while the game is down
void backend_quit(void);              // quitting: the render thread stopped, the GPU idle, caches kept (before exit())

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_QUIT) { LOG("window closed\n"); backend_quit(); exit(0); }
}

static void teardown(void) {
    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(reboot_idle);
    backend_clear_window();
    backend_reset();
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    kernel_reset();
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
    backend_guest_memory_reset();
    g_nmodules = 0;
    g_reboot = RT_REBOOT_NONE;
    LOG("[reboot] game torn down in %llums (%d reset hooks)\n", (unsigned long long)((plat_now_ns() - t0) / 1000000), n);
}

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

#ifdef __linux__
    {   // the window and graphics device first (normally made by the start screen or ui_run), so the guest heap can be
        // the driver's memory before any game thread runs (runtime/nvn/vulkan/exec.c backend_guest_heap_prepare)
        extern void ui_window_init(void);
        extern void backend_guest_heap_prepare(void);
        ui_window_init();
        backend_guest_heap_prepare();
    }
#endif
    char why[512];
    if (!game_version_select(root, why, sizeof why)) FATAL("%s\n", why);  // (the address table: game_addresses.h)
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    loader_load(exefs);
    // No inherited randomizer patches are applied in MP4ReCOMP.
    { extern void settings_load(void); settings_load(); }
    kernel_init();
    dispatch_init();

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
            g_system_resource_size = *(uint32_t *)(meta + 0x14);
            uint8_t aci0[0x18];  // the program ID: ACI0 (offset at META+0x70) +0x10
            if (!fseek(f, *(uint32_t *)(meta + 0x70), SEEK_SET) && fread(aci0, 1, sizeof aci0, f) == sizeof aci0 &&
                !memcmp(aci0, "ACI0", 4))
                g_program_id = *(uint64_t *)(aci0 + 0x10);
        }
        fclose(f);
    }
    g_game_is_la = 0;  // MP4-only fork: LA hooks are never active
    LOG("[mp4] legacy title hooks disabled\n");
    LOG("main thread: prio %d, stack 0x%x, program 0x%016llx\n", prio, stack_size, (unsigned long long)g_program_id);

    // nn::init::Start(thread_handle, args_region, init_sdk, init_main); newer SDKs (19: Pokémon Legends Z-A) add a
    // third callback, run after nnMain returns (the modules' finalizers: nothing to do here)
    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    if (!start) FATAL("nn::init::Start not found\n");
    uint64_t init_fn = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t fini_fn = hle_register("<rtld_init_main>", rtld_init_main);
    uint64_t exit_fn = hle_register("<rtld_fini>", rtld_fini);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    kernel_run_main(t, t->handle, 0, init_fn, fini_fn, exit_fn);
}

// The log's first line after the log's own: this build and the machine, for bug reports. Nothing that identifies the
// player (platform.h plat_system_info). Once per session: a restart of this process (the start screen re-executing
// itself for the game) appends to the same log and inherits LASRECOMP_INFO_LOGGED.
static void log_startup_info(void) {
    if (getenv("LASRECOMP_INFO_LOGGED")) return;
    setenv("LASRECOMP_INFO_LOGGED", "1", 1);
    extern const char *larecomp_version(void);  // runtime/ui/launcher.mm
    PlatSysInfo si = {0};
    plat_system_info(&si);
    char cores[96] = "";
    if (si.cores > 0) {
        int n = snprintf(cores, sizeof cores, " %d cores", si.cores);
        if (si.cores_detail[0]) n += snprintf(cores + n, sizeof cores - n, " (%s)", si.cores_detail);
        if (si.threads > si.cores) snprintf(cores + n, sizeof cores - n, " / %d threads", si.threads);
    } else if (si.threads > 0) snprintf(cores, sizeof cores, " %d threads", si.threads);
    unsigned long long tenths = (si.ram * 10 + (1ull << 29)) >> 30;  // (GB to a tenth; whole when it is: 64 GB, 14.5 GB)
    char ram[32] = "RAM unknown";
    if (si.ram && tenths % 10) snprintf(ram, sizeof ram, "%llu.%llu GB RAM", tenths / 10, tenths % 10);
    else if (si.ram) snprintf(ram, sizeof ram, "%llu GB RAM", tenths / 10);
    fprintf(stderr, "[info] MP4ReCOMP %s, %s, %s%s, %s%s%s\n", larecomp_version(), si.os[0] ? si.os : "unknown OS",
            si.cpu[0] ? si.cpu : "unknown CPU", cores, ram, si.package ? ", " : "", si.package ? si.package : "");
}

// MP4-03C: child-only host ABI inspection. This MUST stay ahead of normal boot.
// Path and library are provided by the trusted local diagnostic runner, never UI setup.
// The resulting report remains PRIVATE; the public runner copies only safe categories.
extern int gamelib_probe_private(const char *library_path, const char *expected_id,
                                 uint64_t counts[GAMELIB_MAX_MODULES], unsigned long *native_error);
static int mp4_abi_child(int argc, char **argv) {
#ifdef _WIN32
    if (argc != 5 || !getenv("MP4_03C_PROBE_CHILD")) return 90;
    const GameVersion *v = game_version_of_main(argv[2]);
    FILE *out = fopen(argv[4], "wb");
    if (!out) return 91;
    if (!v || strcmp(v->key, "mp4_update_1_1_0") != 0) {
        fputs("result=VERSION_REJECTED\n", out);
        fclose(out);
        return 92;
    }
    // runtime/gamelib.c computes the ID using the actual Makefile-provided GAMELIB_ID.
    // main.c intentionally does not duplicate the Makefile macro.
    uint64_t counts[GAMELIB_MAX_MODULES] = {0};
    unsigned long native_error = 0;
    int code = gamelib_probe_private(argv[3], v->build_id, counts, &native_error);
    fprintf(out, "result=%s\ncode=%d\nnative_error=%lu\n", code ? "LOAD_BLOCKED" : "HOST_ABI_TABLES_PASS", code, native_error);
    if (!code) {
        fprintf(out, "main=%llu\nsdk=%llu\nsubsdk0=%llu\n",
                (unsigned long long)counts[0], (unsigned long long)counts[1], (unsigned long long)counts[2]);
    }
    fclose(out);
    return code ? 94 : 0;
#else
    (void)argc; (void)argv;
    return 95;
#endif
}

// MP4-03D: isolated, explicitly opt-in guest image mapping and ELF relocation gate.
// This is the real Windows NSO loader, not a simulation, but NO guest code runs.
// Unsafe image/relocation failures are contained to the diagnostic child process.
static int mp4_map_child(int argc, char **argv) {
#ifdef _WIN32
    if (argc != 4 || !getenv("MP4_03D_MAP_CHILD")) return 90;
    if (!argv[2] || !argv[3] || g_nmodules != 0) return 91;
    char main_path[2048];
    int length = snprintf(main_path, sizeof main_path, "%s/main", argv[2]);
    if (length <= 0 || (size_t)length >= sizeof main_path) return 92;
    const GameVersion *v = game_version_of_main(main_path);
    if (!v || strcmp(v->key, "mp4_update_1_1_0")) return 93;
    // The early Windows constructor has reserved the guest window. loader_load
    // commits all three NSOs, resolves symbols, and applies RELA/RELR records.
    // A loader failure, OS exception or FATAL remains PRIVATE to this child.
    loader_load(argv[2]);
    if (g_nmodules != 3) return 94;
    const char *names[3] = {"main", "sdk", "subsdk0"};
    const uint64_t bases[3] = {MAIN_BASE, SDK_BASE, SUBSDK0_BASE};
    for (int i = 0; i < 3; i++) {
        const Module *m = &g_modules[i];
        if (!m->name || strcmp(m->name, names[i]) || m->base != bases[i] ||
            m->size == 0 || m->size > 0x20000000ull ||
            m->base < GUEST_LO || m->base > GUEST_HI - m->size ||
            !m->text_size || !m->nsyms || m->nsyms > 10000000 ||
            m->symtab < m->base || m->symtab >= m->base + m->size ||
            m->strtab < m->base || m->strtab >= m->base + m->size ||
            m->dynamic < m->base || m->dynamic >= m->base + m->size)
            return 95;
    }
    FILE *out = fopen(argv[3], "wb");
    if (!out) return 96;
    fprintf(out, "result=NSO_MAPPED_RELOCATED\nmodules=3\n"
                 "main_bytes=%llu\nsdk_bytes=%llu\nsubsdk0_bytes=%llu\n"
                 "main_symbols=%llu\nsdk_symbols=%llu\nsubsdk0_symbols=%llu\n"
                 "guest_calls=0\n",
            (unsigned long long)g_modules[0].size,
            (unsigned long long)g_modules[1].size,
            (unsigned long long)g_modules[2].size,
            (unsigned long long)g_modules[0].nsyms,
            (unsigned long long)g_modules[1].nsyms,
            (unsigned long long)g_modules[2].nsyms);
    if (fclose(out)) return 97;
    return 0;
#else
    (void)argc; (void)argv;
    return 98;
#endif
}

// MP4-03E. Controlled first native execution of a single translated RET leaf.
// The Python parent independently validates the generated C source. This child
// checks the mapped original instruction, ABI, exact function table and CPU
// state; it exits before running any game startup, threads or graphics.
extern int gamelib_leaf_once_private(const char *path, const char *verified_build_id,
                                     const char *module, uint64_t address,
                                     const char *entry_kind, unsigned long *native_error);
static int mp4_leaf_child(int argc, char **argv) {
#ifdef _WIN32
    if (argc != 8 || !getenv("MP4_03E_LEAF_CHILD")) return 90;
    char main_path[2048];
    int n = snprintf(main_path, sizeof main_path, "%s/main", argv[2]);
    if (n <= 0 || (size_t)n >= sizeof main_path) return 91;
    const GameVersion *v = game_version_of_main(main_path);
    if (!v || strcmp(v->key, "mp4_update_1_1_0") != 0) return 92;
    char *end = NULL;
    unsigned long long candidate = strtoull(argv[5], &end, 16);
    if (!argv[5][0] || !end || *end || !candidate) return 93;
    loader_load(argv[2]);
    unsigned long native_error = 0;
    int status = gamelib_leaf_once_private(argv[3], v->build_id, argv[4],
                                            (uint64_t)candidate, argv[6], &native_error);
    // Never serialize game addresses, original instruction bytes or paths.
    FILE *out = fopen(argv[7], "wb");
    if (!out) return 94;
    fprintf(out, "result=%s\ncode=%d\nnative_error=%lu\n"
                 "translated_guest_calls=%d\ncpu_state_preserved=%d\n",
            status == 0 ? "LEAF_RETURN_PASS" : "LEAF_RETURN_BLOCKED",
            status, native_error, status == 0 ? 1 : 0, status == 0 ? 1 : 0);
    if (fclose(out)) return 95;
    return status == 0 ? 0 : 96;
#else
    (void)argc; (void)argv;
    return 98;
#endif
}

// 03F: isolated, verified register-operation + RET; no boot or guest services.
extern int gamelib_arith_once_private(const char *, const char *, const char *,
                                     uint64_t, const char *, unsigned long *);
static int mp4_arith_child(int argc, char **argv) {
#ifdef _WIN32
    if (argc != 8 || !getenv("MP4_03F_ARITH_CHILD")) return 90;
    char path[2048];
    int n=snprintf(path,sizeof path,"%s/main",argv[2]);
    if (n<=0 || (size_t)n>=sizeof path) return 91;
    const GameVersion *v=game_version_of_main(path);
    if (!v || strcmp(v->key,"mp4_update_1_1_0")) return 92;
    char *end=NULL;
    unsigned long long candidate=strtoull(argv[5],&end,16);
    if (!argv[5][0] || !end || *end || !candidate) return 93;
    loader_load(argv[2]);
    unsigned long native_error=0;
    int status=gamelib_arith_once_private(argv[3],v->build_id,argv[4],
                                          (uint64_t)candidate,argv[6],&native_error);
    FILE *out=fopen(argv[7],"wb");
    if (!out) return 94;
    fprintf(out,"result=%s\ncode=%d\nnative_error=%lu\n"
                "translated_guest_calls=%d\ncpu_expected_matched=%d\nx0_changed=%d\n",
            status==0?"ARITH_PASS":"ARITH_BLOCKED",status,native_error,
            status==0?1:0,status==0?1:0,status==0?1:0);
    if (fclose(out)) return 95;
    return status==0?0:96;
#else
    (void)argc; (void)argv;
    return 98;
#endif
}

// MP4-04A — controlled *attempt* to enter the real Switch SDK initialization
// path in a sacrificial child process. Not a game boot, and not the Play path.
// Progress is private, append-only, and contains stages only (no game bytes).
static FILE *mp4_04a_progress;
static pthread_mutex_t mp4_04b_progress_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t mp4_04a_entry;
static volatile int mp4_04a_seen;
static volatile int mp4_04b_call_seen;
static volatile int mp4_04b_hle_seen;
static volatile int mp4_04b_next_guest_seen;
static void mp4_04a_mark(const char *stage) {
    pthread_mutex_lock(&mp4_04b_progress_lock);
    if (mp4_04a_progress) {
        fprintf(mp4_04a_progress, "stage=%s\n", stage);
        fflush(mp4_04a_progress);
    }
    pthread_mutex_unlock(&mp4_04b_progress_lock);
}
void mp4_04a_guest_dispatch_observed(uint64_t pc) {
    if (pc == mp4_04a_entry && pc &&
        __sync_bool_compare_and_swap(&mp4_04a_seen, 0, 1))
        mp4_04a_mark("GUEST_ENTRY_DISPATCH_RESOLVED");
}
// 04B: these markers record dispatch boundaries, NOT completed guest instructions.
// They are inert outside the isolated initialization child.
void mp4_04b_guest_call_boundary(uint64_t pc) {
    if (!mp4_04a_seen) return;
    if (pc == mp4_04a_entry && pc &&
        __sync_bool_compare_and_swap(&mp4_04b_call_seen, 0, 1))
        mp4_04a_mark("ENTRY_NATIVE_CALL_BOUNDARY");
    else if (pc != mp4_04a_entry &&
             __sync_bool_compare_and_swap(&mp4_04b_next_guest_seen, 0, 1))
        mp4_04a_mark("SUBSEQUENT_DISPATCH_OBSERVED");
}
void mp4_04b_hle_dispatch_observed(void) {
    if (mp4_04a_seen &&
        __sync_bool_compare_and_swap(&mp4_04b_hle_seen, 0, 1))
        mp4_04a_mark("HLE_DISPATCH_OBSERVED");
}
extern int mp4_init_library_private(const char *, const char *);
static int mp4_init_child(int argc, char **argv) {
#ifdef _WIN32
    if (argc != 6 || !getenv("MP4_04A_INIT_CHILD") ||
        !argv[2] || !argv[3] || !argv[4] || !argv[5]) return 90;
    // MP4-04F: this child returns before main() reaches its setvbuf/plat_init, so stderr (redirected to
    // runtime.private.log) stayed buffered and abort() kept the UCRT default of __fastfail. Result: every FATAL and
    // every guest crash report was dropped unflushed and the process died 0xC0000409, whatever the real cause.
    // Unbuffered stderr keeps the FATAL line / "*** exception" report + backtrace; abort() now exits with code 3.
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
#ifdef _WRITE_ABORT_MSG
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    char main_path[2048];
    int n = snprintf(main_path, sizeof main_path, "%s/main", argv[2]);
    if (n <= 0 || (size_t)n >= sizeof main_path) return 91;
    const GameVersion *v = game_version_of_main(main_path);
    if (!v || strcmp(v->key, "mp4_update_1_1_0")) return 92;
    mp4_04a_progress = fopen(argv[4], "wb");
    if (!mp4_04a_progress) return 93;
    mp4_04a_mark("VERSION_VERIFIED");
    loader_load(argv[2]);
    if (g_nmodules != 3) return 94;
    mp4_04a_mark("MODULES_MAPPED");
    if (mp4_init_library_private(argv[3], v->build_id)) return 95;
    mp4_04a_mark("LIBRARY_BOUND");
    // Mirror the normal boot's NPDM-derived main-thread configuration so
    // early GetInfo and thread setup do not inherit LA placeholder values.
    char npdm_path[2048];
    n = snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", argv[2]);
    if (n <= 0 || (size_t)n >= sizeof npdm_path) return 99;
    uint32_t stack_size = 0x100000;
    int priority = 44;
    FILE *nf = fopen(npdm_path, "rb");
    if (!nf) return 100;
    uint8_t meta[0x80];
    if (fread(meta, 1, sizeof meta, nf) != sizeof meta ||
        memcmp(meta, "META", 4)) { fclose(nf); return 101; }
    priority = meta[0xE];
    uint32_t requested_stack = 0;
    memcpy(&requested_stack, meta + 0x1C, 4);
    if (requested_stack >= 0x10000 && requested_stack <= 0x1000000)
        stack_size = requested_stack;
    uint32_t resource = 0;
    memcpy(&resource, meta + 0x14, 4);
    g_system_resource_size = resource;
    uint32_t aci_off = 0;
    memcpy(&aci_off, meta + 0x70, 4);
    uint8_t aci[0x18];
    if (aci_off && !fseek(nf, (long)aci_off, SEEK_SET) &&
        fread(aci, 1, sizeof aci, nf) == sizeof aci &&
        !memcmp(aci, "ACI0", 4))
        memcpy(&g_program_id, aci + 0x10, 8);
    fclose(nf);
    g_game_is_la = 0;
    // The real startup thread expects guest kernel regions, HLE dispatch and
    // TLS. Use the existing runtime setup rather than a handmade CPU stack.
    kernel_init();
    dispatch_init();
    mp4_04a_mark("KERNEL_DISPATCH_READY");
    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    if (!start) { mp4_04a_mark("INIT_SYMBOL_MISSING"); return 96; }
    const Module *owner = NULL;
    for (int i = 0; i < g_nmodules; i++) {
        const Module *m = &g_modules[i];
        if (start >= m->base + m->text_off &&
            start - (m->base + m->text_off) < m->text_size) { owner = m; break; }
    }
    if (!owner || !dispatch_lookup(start)) {
        mp4_04a_mark("INIT_FUNCTION_NOT_TRANSLATED"); return 97;
    }
    mp4_04a_entry = start;
    mp4_04a_mark("INIT_ENTRY_RESOLVED");
    // Avoid the real game data root. HLE may attempt file operations, so all
    // relative outputs go to the dedicated local-private test sandbox.
    g_romfs_dir = strdup(argv[5]);
    // Match the normal boot's rtld callbacks without unlocking normal Play.
    uint64_t sdk_init = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t main_init = hle_register("<rtld_init_main>", rtld_init_main);
    uint64_t fini = hle_register("<rtld_fini>", rtld_fini);
    KThread *t = kernel_create_main_thread(start, stack_size, priority);
    if (!t) return 98;
    mp4_04a_mark("MAIN_THREAD_CREATED");
    kernel_run_main(t, t->handle, 0, sdk_init, main_init, fini);
    mp4_04a_mark("MAIN_THREAD_STARTED");
    // Bounded observation window; the Python supervisor adds an independent
    // wall-clock timeout and kills the entire child if it hangs.
    // MP4-04F: MP4_INIT_OBSERVE_MS widens the window (default 1 s, max 120 s) so later blockers get reached.
    int observe_ms = 1000;
    { const char *e = getenv("MP4_INIT_OBSERVE_MS"); if (e && atoi(e) > 0) observe_ms = atoi(e) > 120000 ? 120000 : atoi(e); }
    LOG("[mp4-04f] romfs root %s, observing %d ms\n", g_romfs_dir, observe_ms);
    for (int i = 0; i < observe_ms / 50; i++) SDL_Delay(50);
    mp4_04a_mark("OBSERVATION_WINDOW_COMPLETE");
    pthread_mutex_lock(&mp4_04b_progress_lock);
    FILE *completed = mp4_04a_progress;
    mp4_04a_progress = NULL;
    if (completed) fclose(completed);
    pthread_mutex_unlock(&mp4_04b_progress_lock);
    return 0;
#else
    (void)argc; (void)argv;
    return 99;
#endif
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--mp4-abi-child")) return mp4_abi_child(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--mp4-map-child")) return mp4_map_child(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--mp4-leaf-child")) return mp4_leaf_child(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--mp4-arith-child")) return mp4_arith_child(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--mp4-init-child")) return mp4_init_child(argc, argv);
    plat_init();
    log_startup_info();
    if (getenv("LARECOMP_REEXEC")) {  // (reserve_guest_space started this process again)
        const char *why = getenv("LARECOMP_REEXEC_WHY"), *n = getenv("LARECOMP_REEXEC");
        if (!why) LOG("[boot] started again (try %s) (LARECOMP_REEXEC set by the caller)\n", n);
        else if (!strcmp(why, REEXEC_FORCED)) LOG("[boot] started again (try %s): %s\n", n, why);
        else LOG("[boot] started again (try %s): the guest address range was in use%s%s\n", n, *why ? ": " : "", why);
    }
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    const char *root = "extracted";  // (in the data root)
    // LARECOMP_NO_LAUNCHER=1 (tools/game_slot.sh sets it for every test run): never the start screen - it can
    // delete game files, and a test's extracted/ may be a link to someone else's. Where it would come up (a forced
    // start screen, "Title screen" in game) the app exits instead. =0: off (start screen tests, scratch data root).
    const char *nl = getenv("LARECOMP_NO_LAUNCHER");
    bool no_launcher = nl && *nl && strcmp(nl, "0");
    bool skip_launcher = no_launcher || getenv("LARECOMP_INPUT");  // tests boot straight in
    if (getenv("LARECOMP_FORCE_LAUNCHER")) skip_launcher = false;  // (test: the start screen, then the scripted input)
    static char arg_root[1024];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--play")) skip_launcher = true;
        else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) root = argv[i];  // (relative to where we started)
        else if (argv[i][0] != '-') root = arg_root;
    }
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    static char mp4_root[1100];
    if (!strcmp(root, "extracted")) {  // MP4-UI-02: the default root is empty: the folder Prepare set up
        char dll[1100], mp[1200];
        snprintf(mp, sizeof mp, "%s/exefs/main", root);
        FILE *probe = fopen(mp, "rb");
        if (probe) fclose(probe);
        else if (mp4_game_pointer(mp4_root, sizeof mp4_root, dll, sizeof dll)) root = mp4_root;
    }
    {   // Pokémon Legends Z-A (exefs/main build 7222e13ecf6adb32: 1.0.0, 8a1c86c437394b69: 2.0.0,
        // b1f12fd919eae86a: 2.0.2): the start screen sets its files up from the player's packages (zaimport). Started
        // without a log redirect (a double click): the log goes to logs/play.log (the previous one: logs/play-anterior.log).
        static const uint8_t za_build[][8] = {{0x72, 0x22, 0xe1, 0x3e, 0xcf, 0x6a, 0xdb, 0x32},
                                              {0x8a, 0x1c, 0x86, 0xc4, 0x37, 0x39, 0x4b, 0x69},
                                              {0xb1, 0xf1, 0x2f, 0xd9, 0x19, 0xea, 0xe8, 0x6a}};
        char mp[1100];
        uint8_t id[8] = {0};
        snprintf(mp, sizeof mp, "%s/exefs/main", root);
        FILE *f = fopen(mp, "rb");
        if (f) { fseek(f, 0x40, SEEK_SET); if (fread(id, 1, 8, f) != 8) memset(id, 0, 8); fclose(f); }
        bool is_za = !memcmp(id, za_build[0], 8) || !memcmp(id, za_build[1], 8) || !memcmp(id, za_build[2], 8);
        if (is_za || mp4_root_is_update(root)) {  // (MP4-UI-02: Metroid Prime 4 1.1.0 keeps a log the same way)
            // (the start screen is ZA Recomp's own since v0.1.9: shown on every start, set up or not - Play,
            // Mods, Saves; --play still goes straight into the game)
#ifdef _WIN32
            extern int rt_stderr_is_console(void);
            if (rt_stderr_is_console()) {
                SDL_CreateDirectory("logs");
                // A session that ended in a crash keeps its log aside (logs/crash-<date>.log, the last 3): two more
                // starts rotated it away before (#151: the first start after the recompile crashed, its play.log gone
                // by the time the player looked) - platform/windows.c
                extern void plat_keep_crash_log(void);
                plat_keep_crash_log();
                remove("logs/play-anterior.log");
                rename("logs/play.log", "logs/play-anterior.log");
                if (freopen("logs/play.log", "w", stderr)) {
                    setvbuf(stderr, NULL, _IONBF, 0);
                    extern void rt_log_moved(const char *path);
                    rt_log_moved("logs/play.log");  // (the crash dialog's "Log file:")
                }
            }
#endif
            // the button icons, if this copy never got them (set up before they existed): made aside for the next
            // start (runtime/ui/launcher.mm; not in scripted runs, which compare pictures)
            extern void launcher_prompts_kick(const char *root);
            if (is_za && skip_launcher && !getenv("LARECOMP_INPUT") && !getenv("LARECOMP_HOST_INPUT"))
                launcher_prompts_kick(root);
        }
    }
    log_system();
    for (bool title = !skip_launcher;;) {
        if (title && no_launcher) {
            fprintf(stderr, "[main] LARECOMP_NO_LAUNCHER is set: not showing the start screen - exiting\n");
            exit(3);
        }
        if (title) {  // start screen (runtime/ui/launcher.mm): game files setup, seed choice, settings
            extern void launcher_run(const char *root);
            extern const char *launcher_root(void);
            launcher_run(root);
            snprintf(mp4_root, sizeof mp4_root, "%s", launcher_root());  // (MP4-UI-02: Prepare may have set one up)
            root = mp4_root;
        }
        mp4_boot_env(root);
        boot(root);
        // AUD01-019: the save watcher polls save/save_0 and prunes snapshots there; MP4's save layout isn't validated
        // yet, so it is off unless LARECOMP_SAVEWATCH=1 (it never captured an MP4 save: no snapshots exist)
        savewatch_start(g_settings.auto_save_backup && getenv("LARECOMP_SAVEWATCH") && atoi(getenv("LARECOMP_SAVEWATCH")) > 0);
        int kind = ui_run();  // window and input on the main thread; returns when a reboot is requested
        savewatch_stop();  // never race the launcher's save import / restore
        teardown();
        title = kind == RT_REBOOT_TITLE;
    }
}
