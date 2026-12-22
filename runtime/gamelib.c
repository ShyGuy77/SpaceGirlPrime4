// Loads the recompiled game code library (runtime/gamelib.h).
#include "gamelib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "gamebuild.h"
#include "paths.h"
#include "rt.h"

static const GameLibTables *g_tables;
#define MAX_HOST_NAME 260
static char g_error[256];

bool gamelib_old_cpu(void) {
#if defined(__x86_64__)
    const char *e = getenv("LARECOMP_OLD_CPU");  // (testing it on a newer CPU)
    if (e && *e == '1') return true;
    __builtin_cpu_init();
    return !(__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi2"));
#else
    return false;
#endif
}

// The library's id file (<library>.id, written next to it by the build): its id (gamelib_full_id), read without
// loading it.
static bool id_matches(const char *lib, const char *want) {
    char path[1100], id[128] = {0};
    snprintf(path, sizeof path, "%s.id", lib);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(id, 1, sizeof id - 1, f);
    fclose(f);
    while (n && (id[n - 1] == '\n' || id[n - 1] == '\r')) id[--n] = 0;
    return !strcmp(id, want);
}

static bool exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

// MP4-ID1: which program file a game library was linked for. On Windows the game code calls the runtime's functions
// through the import library made when the .exe was linked, so the library's PE import directory names that .exe
// (mp4recomp.exe). The .id says what the code is; this says whose functions it calls. A library linked for another
// program file (e.g. lasrecomp.exe, before ID1) can't load here - or, worse, makes Windows load a stray copy of that
// .exe as a library - so it is rejected before loading, whatever its .id says: Prepare relinks it.
// 1: it imports this program file (and no other .exe); 0: it imports another .exe (named in other); -1: no .exe import
// found or not a readable x64 PE file. Elsewhere (no import by file name): always 1.
#ifdef _WIN32
static bool read_at(FILE *f, uint64_t off, void *buf, size_t n) {
    return _fseeki64(f, (long long)off, SEEK_SET) == 0 && fread(buf, 1, n, f) == n;
}
static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
// An RVA's file offset through the section table (0: in no section's file data)
static uint64_t rva_to_off(FILE *f, uint64_t sec_at, uint16_t nsec, uint32_t rva) {
    uint8_t sec[40];
    for (uint16_t i = 0; i < nsec; i++) {
        if (!read_at(f, sec_at + 40ull * i, sec, sizeof sec)) return 0;
        uint32_t va = u32(sec + 12), raw_size = u32(sec + 16), raw_at = u32(sec + 20);
        if (rva >= va && rva - va < raw_size) return (uint64_t)raw_at + (rva - va);
    }
    return 0;
}

int gamelib_host_import(const char *lib, char *other, size_t other_size) {
    if (other && other_size) other[0] = 0;
    // AUD01-024: the program file's own path can be longer than MAX_PATH; only its name is compared (ASCII import names)
    static __thread wchar_t wself[32768];
    DWORD sn = GetModuleFileNameW(NULL, wself, (DWORD)(sizeof wself / sizeof wself[0]));
    if (!sn || sn >= sizeof wself / sizeof wself[0]) return -1;
    const wchar_t *wname = wcsrchr(wself, L'\\');
    wname = wname ? wname + 1 : wself;
    char self_name[MAX_PATH];
    int un = WideCharToMultiByte(CP_UTF8, 0, wname, -1, self_name, (int)sizeof self_name, NULL, NULL);
    if (un <= 1) return -1;
    FILE *f = fopen(lib, "rb");
    if (!f) return -1;
    int result = -1;
    uint8_t dos[64], nt[24 + 240];
    if (!read_at(f, 0, dos, sizeof dos) || dos[0] != 'M' || dos[1] != 'Z') goto done;
    uint32_t pe = u32(dos + 0x3c);
    if (!read_at(f, pe, nt, sizeof nt) || memcmp(nt, "PE\0\0", 4) || u16(nt + 4) != 0x8664) goto done;
    uint16_t nsec = u16(nt + 6), opt_size = u16(nt + 20);
    const uint8_t *opt = nt + 24;
    if (u16(opt) != 0x20b || opt_size < 112 + 16 || u32(opt + 108) < 2 || nsec == 0 || nsec > 96) goto done;
    uint32_t imp_rva = u32(opt + 112 + 8);  // DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]
    if (!imp_rva) goto done;
    uint64_t sec_at = (uint64_t)pe + 24 + opt_size;
    uint64_t desc_at = rva_to_off(f, sec_at, nsec, imp_rva);
    if (!desc_at) goto done;
    int exes = 0, ours = 0;
    bool ended = false;
    for (int d = 0; d < 4096; d++) {
        uint8_t desc[20];
        if (!read_at(f, desc_at + 20ull * d, desc, sizeof desc)) goto done;
        uint32_t name_rva = u32(desc + 12);
        if (!name_rva && !u32(desc) && !u32(desc + 16)) { ended = true; break; }  // (the all-zero terminator)
        uint64_t name_at = rva_to_off(f, sec_at, nsec, name_rva);
        char name[MAX_PATH] = {0};
        if (!name_at || _fseeki64(f, (long long)name_at, SEEK_SET) || !fgets(name, sizeof name, f)) goto done;
        name[strcspn(name, "\r\n")] = 0;
        size_t len = strnlen(name, sizeof name);
        if (len < 4 || _stricmp(name + len - 4, ".exe")) continue;
        exes++;
        if (!_stricmp(name, self_name)) ours++;
        else if (other && other_size && !other[0]) snprintf(other, other_size, "%s", name);
    }
    if (!ended) goto done;  // AUD01-024: no terminator within 4096 descriptors: not a usable import table
    result = exes == 0 ? -1 : (ours == exes ? 1 : 0);
done:
    fclose(f);
    return result;
}
#else
int gamelib_host_import(const char *lib, char *other, size_t other_size) {
    (void)lib;
    if (other && other_size) other[0] = 0;
    return 1;
}
#endif

// The library may be loaded by this program file (gamelib_host_import); why (when not) for the log / start screen.
static bool host_matches(const char *lib, char *why, size_t why_size) {
    char other[MAX_HOST_NAME] = "";
    int r = gamelib_host_import(lib, other, sizeof other);
    if (r == 1) return true;
    if (why && why_size) {
        if (r == 0) snprintf(why, why_size, "%s was built for %s, not this program: run Prepare to relink it", lib, other);
        else snprintf(why, why_size, "%s is not a game library for this program (no program-file import): run Prepare", lib);
    }
    return false;
}

// The places to look, in order (gamelib.h). Returns how many were filled.
static int candidates(const char *game_dir, char out[3][1100]) {
    int n = 0;
    const char *env = getenv("LARECOMP_GAME_LIB");
    if (env && *env) snprintf(out[n++], 1100, "%s", env);
    char exe_side[1024];
    if (rt_resource(GAMELIB_NAME, NULL, exe_side, sizeof exe_side) && exists(exe_side))
        snprintf(out[n++], 1100, "%s", exe_side);
    if (game_dir) snprintf(out[n++], 1100, "%s/%s", game_dir, GAMELIB_NAME);
    return n;
}

bool gamelib_present(const char *game_dir) {
    if (g_tables) return true;
    char want[GAMELIB_FULL_ID_SIZE];
    if (!game_dir || !gamelib_full_id(game_dir, want, sizeof want)) return false;
    char c[3][1100];
    int n = candidates(game_dir, c);
    for (int i = 0; i < n; i++)
        if (exists(c[i]) && id_matches(c[i], want) && host_matches(c[i], NULL, 0)) return true;
    return false;
}

bool gamelib_dll_matches(const char *lib, const char *game_dir) {
    if (!lib || !*lib || !game_dir || !*game_dir) return false;
    char want[GAMELIB_FULL_ID_SIZE];
    if (!gamelib_full_id(game_dir, want, sizeof want)) return false;
    if (!exists(lib) || !id_matches(lib, want)) return false;
    char why[sizeof g_error];
    if (!host_matches(lib, why, sizeof why)) {
        LOG("[gamelib] REJECTED %s\n", why);
        return false;
    }
    return true;
}

static const GameLibTables *open_lib(const char *path, const char *want) {
    if (!host_matches(path, g_error, sizeof g_error)) return NULL;  // (MP4-ID1: also a LARECOMP_GAME_LIB given one)
#ifdef _WIN32
    // An absolute path (backslashes) and a restricted dependency search: the library's own folder, the program's and
    // System32 - never the current directory or PATH (CODE-AUDIT-01E, AUD01-010; as the MP4-04A probes below).
    char full[MAX_PATH];
    DWORD fl = GetFullPathNameA(path, sizeof full, full, NULL);
    if (!fl || fl >= sizeof full) { snprintf(g_error, sizeof g_error, "can't resolve %s", path); return NULL; }
    for (char *s = full; *s; s++) if (*s == '/') *s = '\\';
    HMODULE h = LoadLibraryExA(full, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h) { snprintf(g_error, sizeof g_error, "can't load %s (error %lu)", path, GetLastError()); return NULL; }
    GameLibEntry entry = (GameLibEntry)(void *)GetProcAddress(h, GAMELIB_ENTRY);
#define UNLOAD() FreeLibrary(h)
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { snprintf(g_error, sizeof g_error, "%s", dlerror()); return NULL; }
    GameLibEntry entry = (GameLibEntry)dlsym(h, GAMELIB_ENTRY);
#define UNLOAD() dlclose(h)
#endif
    // A rejected library is unloaded again: it stayed loaded (and locked on Windows, so Prepare couldn't replace it).
    if (!entry) { snprintf(g_error, sizeof g_error, "%s: not game code", path); UNLOAD(); return NULL; }
    const GameLibTables *t = entry();
    if (!t || t->abi != GAMELIB_ABI || !t->id || strcmp(t->id, want) ||
        t->nmods != GAMELIB_MAX_MODULES || !t->mods) {
        snprintf(g_error, sizeof g_error, "%s has the wrong MP4 ABI or game version", path);
        UNLOAD();
        return NULL;
    }
    static const char *names[GAMELIB_MAX_MODULES] = {"main", "sdk", "subsdk0"};
    for (uint32_t i = 0; i < t->nmods; i++) {
        const GameLibModule *m = &t->mods[i];
        if (!m->name || strcmp(m->name, names[i]) || !m->addrs || !m->fns || !m->count || !*m->count) {
            snprintf(g_error, sizeof g_error, "%s has incomplete MP4 module tables", path);
            UNLOAD();
            return NULL;
        }
    }
#undef UNLOAD
    return t;
}

// MP4-04A: isolated startup probe only. Bind the verified private DLL into the
// existing dispatcher without pretending game_version_select is boot-ready.
// The child is launched with a separate environment flag and dies after its
// bounded diagnostic window; no normal Play path calls this function.
int mp4_init_library_private(const char *path, const char *build_id) {
    if (!getenv("MP4_04A_INIT_CHILD") || !path || !build_id ||
        strlen(build_id) != 40 || g_tables) return 1;
    char want[GAMELIB_FULL_ID_SIZE];
    int n = snprintf(want, sizeof want, "%s%s-%.16s", GAMELIB_ID,
                     gamelib_old_cpu() ? "-v2" : "", build_id);
    if (n <= 0 || (size_t)n >= sizeof want) return 2;
    const GameLibTables *t = open_lib(path, want);
    if (!t) return 3;
    g_tables = t;
    return 0;
}

bool gamelib_load(const char *game_dir, char *why, size_t why_size) {
    // AUD01-024: tried again on the next boot while no library is loaded (e.g. after Prepare built one on the start
    // screen); a loaded library stays for the session (the dispatcher's tables point into it)
    if (!g_tables) {
        snprintf(g_error, sizeof g_error, "the game code hasn't been built: set up the game files on the start screen");
        char want[GAMELIB_FULL_ID_SIZE] = "";
        if (!game_dir || !gamelib_full_id(game_dir, want, sizeof want)) {
            snprintf(g_error, sizeof g_error, "the game files' exefs/main is missing or unreadable");
            if (why) snprintf(why, why_size, "%s", g_error);
            return false;
        }
        char c[3][1100];
        int n = candidates(game_dir, c);
        const char *env = getenv("LARECOMP_GAME_LIB");
        for (int i = 0; i < n && !g_tables; i++) {
            if (!exists(c[i])) continue;
            bool given = i == 0 && env && *env;  // LARECOMP_GAME_LIB: loaded as given, the library's own id decides
            if (!given && !id_matches(c[i], want)) {
                snprintf(g_error, sizeof g_error, "%s was built for another version", c[i]);
                continue;
            }
            g_tables = open_lib(c[i], want);
            if (g_tables) {
                for (uint32_t j = 0; j < g_tables->nmods; j++)
                    LOG("[gamelib] %s: %s %llu functions\n", c[i], g_tables->mods[j].name,
                        (unsigned long long)*g_tables->mods[j].count);
            } else {
                LOG("[gamelib] REJECTED %s: %s\n", c[i], g_error);
            }
        }
    }
    if (!g_tables && why) snprintf(why, why_size, "%s", g_error);
    return g_tables != NULL;
}

const GameLibTables *gamelib_tables(void) { return g_tables; }

// MP4-03C controlled ABI probe; called ONLY by the --mp4-abi-child process.
// Dynamic loading and the lasgame_tables host entry occur in that disposable child.
// No GameLibModule::fns / guest instruction pointers are invoked.
// Returns status categories, not potentially sensitive filesystem paths.
int gamelib_probe_private(const char *library_path, const char *verified_build_id,
                          uint64_t counts[GAMELIB_MAX_MODULES], unsigned long *native_error) {
    if (native_error) *native_error = 0;
    if (!library_path || !verified_build_id || strlen(verified_build_id) < 16 || !counts) return 1;
    char expected_id[GAMELIB_FULL_ID_SIZE];
    int len = snprintf(expected_id, sizeof expected_id, "%s%s-%.16s", GAMELIB_ID,
                       gamelib_old_cpu() ? "-v2" : "", verified_build_id);
    if (len <= 0 || (size_t)len >= sizeof expected_id) return 1;
    for (unsigned i = 0; i < GAMELIB_MAX_MODULES; i++) counts[i] = 0;
#ifdef _WIN32
    // MP4-ID1: a library linked for another program file is never loaded (10: wrong host program file)
    if (gamelib_host_import(library_path, NULL, 0) != 1) return 10;
    // Absolute library path and restricted dependency lookup: never search the current directory.
    HMODULE h = LoadLibraryExA(library_path, NULL,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h) {
        if (native_error) *native_error = GetLastError();
        return 2;
    }
    GameLibEntry entry = (GameLibEntry)(void *)GetProcAddress(h, GAMELIB_ENTRY);
    if (!entry) { FreeLibrary(h); return 3; }
    const GameLibTables *t = entry(); // Host wrapper ONLY; never call translated guest functions.
    if (!t) { FreeLibrary(h); return 4; }
    if (t->abi != GAMELIB_ABI) { FreeLibrary(h); return 5; }
    if (!t->id || strcmp(t->id, expected_id)) { FreeLibrary(h); return 6; }
    if (t->nmods != GAMELIB_MAX_MODULES || !t->mods) { FreeLibrary(h); return 7; }
    static const char *names[GAMELIB_MAX_MODULES] = {"main", "sdk", "subsdk0"};
    int result = 0;
    for (unsigned i = 0; i < GAMELIB_MAX_MODULES; i++) {
        const GameLibModule *m = &t->mods[i];
        if (!m->name || strcmp(m->name, names[i]) || !m->addrs || !m->fns || !m->count ||
            !*m->count || *m->count > 10000000ULL) { result = 8; break; }
        counts[i] = *m->count;
    }
    FreeLibrary(h);
    return result;
#else
    (void)library_path;
    (void)expected_id;
    return 9;
#endif
}

// MP4-03E. Deliberately narrow guest execution experiment. The PRIVATE Python
// verifier only chooses an exact, generated one-instruction RET leaf. This
// function re-verifies the original mapped AArch64 RET opcode, table identity
// and CPU-state preservation in a disposable Windows child process.
// Never use this function in normal gameplay or call an arbitrary guest entry.
int gamelib_leaf_once_private(const char *path, const char *verified_build_id,
                              const char *module, uint64_t address,
                              const char *entry_kind, unsigned long *native_error) {
#ifdef _WIN32
    if (native_error) *native_error = 0;
    if (!path || !verified_build_id || strlen(verified_build_id) < 16 ||
        !module || !entry_kind || (address & 3) || g_nmodules != 3) return 1;
    char want[GAMELIB_FULL_ID_SIZE];
    int len = snprintf(want, sizeof want, "%s%s-%.16s", GAMELIB_ID,
                       gamelib_old_cpu() ? "-v2" : "", verified_build_id);
    if (len <= 0 || (size_t)len >= sizeof want) return 1;
    static const char *names[GAMELIB_MAX_MODULES] = {"main", "sdk", "subsdk0"};
    int which = -1;
    for (int i = 0; i < GAMELIB_MAX_MODULES; i++)
        if (!strcmp(module, names[i])) which = i;
    if (which < 0) return 2;
    const Module *mapped = &g_modules[which];
    if (!mapped->name || strcmp(mapped->name, module) ||
        address < mapped->base || address >= mapped->base + mapped->size ||
        mapped->text_size < 4 ||
        address < mapped->base + mapped->text_off ||
        address - (mapped->base + mapped->text_off) > mapped->text_size - 4) return 3;
    // Verify original mapped instruction(s) independently of Python/source C.
    // Only RET, or an exact NOP;RET pair are permitted. No general execution.
    const int nop_ret = !strcmp(entry_kind, "NOP_RET");
    if (!nop_ret && strcmp(entry_kind, "RET")) return 4;
    uint32_t original = 0;
    memcpy(&original, (const void *)(uintptr_t)address, sizeof original);
    if (nop_ret) {
        if (mapped->text_size < 8 ||
            address - (mapped->base + mapped->text_off) > mapped->text_size - 8) return 4;
        uint32_t next = 0;
        memcpy(&next, (const void *)(uintptr_t)(address + 4), sizeof next);
        if (original != 0xD503201Fu || next != 0xD65F03C0u) return 4;
    } else if (original != 0xD65F03C0u) return 4;
    HMODULE h = LoadLibraryExA(path, NULL,
                              LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h) { if (native_error) *native_error = GetLastError(); return 5; }
    int status = 6;
    GameLibEntry entry = (GameLibEntry)(void *)GetProcAddress(h, GAMELIB_ENTRY);
    if (!entry) goto done;
    const GameLibTables *t = entry();
    if (!t || t->abi != GAMELIB_ABI || !t->id || strcmp(t->id, want) ||
        t->nmods != GAMELIB_MAX_MODULES || !t->mods) goto done;
    const GameLibModule *m = &t->mods[which];
    if (!m->name || strcmp(m->name, module) || !m->addrs || !m->fns ||
        !m->count || !*m->count || *m->count > 10000000ULL) goto done;
    // Validate the monotonic address table around the selected function.
    uint64_t lo = 0, hi = *m->count;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (m->addrs[mid] < address) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= *m->count || m->addrs[lo] != address || !m->fns[lo] ||
        (lo && m->addrs[lo - 1] >= address) ||
        (lo + 1 < *m->count && m->addrs[lo + 1] <= address)) {
        status = 7;
        goto done;
    }
    Cpu c;
    memset(&c, 0, sizeof c);
    c.x[0] = 0x123456789ABCDEF0ull;
    c.x[1] = 0x0FEDCBA987654321ull;
    c.x[30] = 0x1122334455667788ull;
    c.sp = 0x7000001000ull;
    c.nzcv = 0xA0000000ull;
    Cpu before;
    memcpy(&before, &c, sizeof c);
    // Selected entry source + original code were verified for RET or NOP;RET.
    // This is a bounded translated call, not a game initialization attempt.
    m->fns[lo](&c);
    status = memcmp(&before, &c, sizeof c) == 0 ? 0 : 8;
done:
    FreeLibrary(h);
    return status;
#else
    (void)path; (void)verified_build_id; (void)module; (void)address; (void)entry_kind; (void)native_error;
    return 9;
#endif
}

// MP4-03F: one strictly verified translated integer register operation + RET.
// Python checks original code, generated C and table; the child independently
// rechecks raw mapped words, ABI, function pointer, and exact Cpu state.
// Never callable from normal Play or boot.
static int mp4_arith_expected(uint32_t w, const char *kind, uint64_t *out) {
    const uint64_t x0 = 0x123456789ABCDEF0ull;
    const uint64_t x1 = 0x0FEDCBA987654321ull;
    uint32_t imm12 = (w >> 10) & 0xFFFu;
    if (imm12 && (w & 0xFFC003FFu) == 0x91000000u && !strcmp(kind,"ADD64")) { *out=x0+imm12; return 1; }
    if (imm12 && (w & 0xFFC003FFu) == 0xD1000000u && !strcmp(kind,"SUB64")) { *out=x0-imm12; return 1; }
    if (imm12 && (w & 0xFFC003FFu) == 0x11000000u && !strcmp(kind,"ADD32")) { *out=(uint32_t)((uint32_t)x0+imm12); return 1; }
    if (imm12 && (w & 0xFFC003FFu) == 0x51000000u && !strcmp(kind,"SUB32")) { *out=(uint32_t)((uint32_t)x0-imm12); return 1; }
    struct Mp4Wide { uint32_t pattern; const char *name; unsigned bits; unsigned complement; };
    static const struct Mp4Wide wide[] = {
        {0xD2800000u,"MOVZ64",64,0}, {0x92800000u,"MOVN64",64,1},
        {0x52800000u,"MOVZ32",32,0}, {0x12800000u,"MOVN32",32,1}
    };
    for (unsigned i=0;i<sizeof(wide)/sizeof(wide[0]);i++) {
        if ((w & 0xFF80001Fu)!=wide[i].pattern || strcmp(kind,wide[i].name)) continue;
        unsigned hw=(w>>21)&3u;
        if (wide[i].bits==32 && hw>1u) return 0;
        uint64_t imm=(uint64_t)((w>>5)&0xffffu)<<(hw*16u);
        *out=wide[i].complement ? (~imm & (wide[i].bits==32 ? 0xFFFFFFFFull:~0ull)): imm;
        return 1;
    }
    if (w==0xAA0103E0u && !strcmp(kind,"MOVX1")) { *out=x1; return 1; }
    if (w==0x2A0103E0u && !strcmp(kind,"MOVW1")) { *out=(uint32_t)x1; return 1; }
    return 0;
}

int gamelib_arith_once_private(const char *path, const char *verified_build_id,
                               const char *module, uint64_t address,
                               const char *kind, unsigned long *native_error) {
#ifdef _WIN32
    if (native_error) *native_error=0;
    if (!path || !verified_build_id || strlen(verified_build_id)<16 || !module || !kind ||
        (address&3u) || g_nmodules!=3) return 1;
    char want[GAMELIB_FULL_ID_SIZE];
    int len=snprintf(want,sizeof want,"%s%s-%.16s",GAMELIB_ID,
                     gamelib_old_cpu()?"-v2":"",verified_build_id);
    if (len<=0 || (size_t)len>=sizeof want) return 1;
    static const char *names[GAMELIB_MAX_MODULES]={"main","sdk","subsdk0"};
    int which=-1;
    for (int i=0;i<GAMELIB_MAX_MODULES;i++) if (!strcmp(module,names[i])) which=i;
    if (which<0) return 2;
    const Module *mapped=&g_modules[which];
    if (!mapped->name || strcmp(mapped->name,module) ||
        address < mapped->base || address >= mapped->base + mapped->size ||
        mapped->text_size<8 || address < mapped->base + mapped->text_off ||
        address-(mapped->base + mapped->text_off)>mapped->text_size-8) return 3;
    uint32_t words[3]={0};
    memcpy(&words[0],(const void *)(uintptr_t)address,8);
    int skip=words[0]==0xD503201Fu;
    if (skip) {
        if (mapped->text_size<12 ||
            address-(mapped->base + mapped->text_off)>mapped->text_size-12) return 4;
        memcpy(&words[2],(const void *)(uintptr_t)(address+8),4);
    }
    if (words[skip+1]!=0xD65F03C0u) return 4;
    uint64_t expected=0;
    if (!mp4_arith_expected(words[skip],kind,&expected) || expected==0x123456789ABCDEF0ull) return 4;
    HMODULE h=LoadLibraryExA(path,NULL,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h) { if (native_error) *native_error=GetLastError(); return 5; }
    int status=6;
    GameLibEntry entry=(GameLibEntry)(void *)GetProcAddress(h,GAMELIB_ENTRY);
    if (!entry) goto done;
    const GameLibTables *t=entry();
    if (!t || t->abi!=GAMELIB_ABI || !t->id || strcmp(t->id,want) ||
        t->nmods!=GAMELIB_MAX_MODULES || !t->mods) goto done;
    const GameLibModule *m=&t->mods[which];
    if (!m->name || strcmp(m->name,module) || !m->addrs || !m->fns ||
        !m->count || !*m->count || *m->count>10000000ULL) goto done;
    uint64_t lo=0, hi=*m->count;
    while (lo<hi) {
        uint64_t mid=lo+(hi-lo)/2;
        if (m->addrs[mid]<address) lo=mid+1;
        else hi=mid;
    }
    if (lo>=*m->count || m->addrs[lo]!=address || !m->fns[lo] ||
        (lo && m->addrs[lo-1]>=address) ||
        (lo+1<*m->count && m->addrs[lo+1]<=address)) { status=7; goto done; }
    Cpu c;
    memset(&c,0,sizeof c);
    c.x[0]=0x123456789ABCDEF0ull;
    c.x[1]=0x0FEDCBA987654321ull;
    c.x[30]=0x1122334455667788ull;
    c.sp=0x7000001000ull;
    c.nzcv=0xA0000000ull;
    Cpu prior;
    memcpy(&prior,&c,sizeof c);
    prior.x[0]=expected;
    // Exactly one verified register operation and RET may run in the child.
    m->fns[lo](&c);
    status=memcmp(&prior,&c,sizeof c)==0 ? 0:8;
done:
    FreeLibrary(h);
    return status;
#else
    (void)path;(void)verified_build_id;(void)module;(void)address;(void)kind;(void)native_error;
    return 9;
#endif
}
