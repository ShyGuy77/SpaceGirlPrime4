// Start screen, shown before the game boots (user 2026-10-08, styled after Dusklight's launcher): PLAY (with
// ‹ Vanilla / seed › picker), SETTINGS, QUIT, game-files status at the lower left. Nothing of the game ships with
// LAS Recomp: on first launch the user picks the folder with their own game files (v1.0.0), we check the main
// module's build id, copy the files and build the game's data image; PLAY stays disabled until that worked. The background is a frame of the game's own title movie (from the user's files) once extracted.
//
// Skipped with --play, LARECOMP_NO_LAUNCHER=1, or any scripted test run (LARECOMP_INPUT): tests boot straight in.
// The in-game menu's "Title screen" comes back here without leaving the process (runtime/main.c reboots the game).
#ifdef __APPLE__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <filesystem>  // custom: remove one selected backup without following directory symlinks
#include <fstream>  // FEAT-01 Memory slot persistence
#include <cstdio>
#include <cstdint>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <array>
#include <algorithm>
#include <atomic>
#include <future>
#include <sstream>
#include <random>
#include <map>
#include <set>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // atomic album metadata replacement
#include <shellapi.h>  // move deleted photos to the Windows Recycle Bin
#include <shlobj.h>    // DIAG-01B: folder-only PIDL opening in Explorer
#endif

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "option_rows.h"
#include "osk.h"
#include "pad_nav.h"
#include "morphball_ui.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
#endif
#include "imgui_impl_sdl3.h"

extern "C" {
#include "platform.h"
#include "log_redact.h"  // (AUD01-020: rt_redact)
#include "paths.h"
#include "gamebuild.h"
#include "gamelib.h"
#include "romfs_build.h"
#include "settings.h"
#include "input_bind.h"
bool controls_ui_took_back(void);  // ui/controls_ui.mm: B went back a step on Configure inputs
void input_mouse_release(SDL_Window *w);   // runtime/hle/input.c
void ui_window_init(void);
SDL_Window *ui_window(void);
#ifdef __APPLE__
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
void vk_imgui_backend_shutdown(void);
void vk_ui_beat(const char *stage);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
void vk_imgui_texture_destroy(uint64_t tex);
#endif
}
#ifdef __APPLE__
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// (test) BGRA texture -> PNG (the game renderer's saver isn't up yet before the game boots)
static void save_png(id<MTLTexture> tex, const char *path) {
    size_t w = tex.width, h = tex.height;
    std::vector<uint8_t> px(w * h * 4);
    [tex getBytes:px.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dest) {  // (NULL when the file can't be created, e.g. its folder isn't there: CFRelease(NULL) traps)
        CGImageDestinationAddImage(dest, img, NULL);
        CGImageDestinationFinalize(dest);
        CFRelease(dest);
    } else fprintf(stderr, "[launcher] can't write %s\n", rt_redact(path));
    CFRelease(url), CGImageRelease(img), CGContextRelease(ctx), CGColorSpaceRelease(cs);
}
#endif

// MP4-UI-02: the game files' exefs/main build id. Only 1.1.0 (base + update) plays: the game code is generated and
// compiled for 1.1.0's modules (tools/mp4inspect/build_registry.json). The base game alone (1.0.0,
// e860cbed57b09346) is not accepted.
static const char *build_version(const uint8_t id[8]) {
    static const uint8_t update[8] = {0x82,0x75,0xfb,0xe1,0xec,0x51,0x91,0xc2};
    if (!memcmp(id, update, sizeof update)) return "1.1.0";
    return NULL;
}
static bool build_is_za(const uint8_t id[8]) { (void)id; return false; }
// The release tag this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read
// it): MP4RECOMP local development series, independent from ZA upstream releases.
#define LARECOMP_VERSION "MP4-0.3.0-alpha"
#define MP4_REPO_URL "https://github.com/ShyGuy77/SpaceGirlPrime4"  // (About, Settings > Game > updates, Diagnostics > Report a Bug)
#ifndef MP4_HOST_STEM
#define MP4_HOST_STEM "lasrecomp"  // (Makefile WIN_HOST on Windows: the program file and its log, mp4recomp.log)
#endif
extern "C" const char *rt_version(void) { return LARECOMP_VERSION; }  // (runtime/main.c: the log's first line)
extern "C" const char *larecomp_version(void) { return LARECOMP_VERSION; }  // (the shader caches' tag)

// ------------------------------------------------------------------ language
// The start screen speaks English or Portuguese: settings ui_lang (the PT | EN switch in its top bar), auto = the
// system's language (Portuguese when it is, else English). TR("English", "Português") picks the line. Logs stay English.
// The F1 menu follows the same setting (UI_TR, runtime/settings.h).
static bool g_pt;
#define TR(en, pt) (g_pt ? (pt) : (en))
static void lang_update(void) { g_pt = settings_ui_portuguese(); }  // (runtime/settings.c: the F1 menu speaks it too)

// ------------------------------------------------------------------ update check
// The start screen asks GitHub for the project's releases once per launch (a background curl, which macOS and
// Windows 10+ ship) and offers the best one if it outranks this build: any v<x.y.z> above every beta, betas by
// number; other tags are ignored. Offline / no curl / anything unexpected: nothing is shown.
#define RELEASES_URL "https://api.github.com/repos/Hexveil404/PokeZ-ARecomp/releases?per_page=100"
#define RELEASE_PAGE "https://github.com/Hexveil404/PokeZ-ARecomp/releases/tag/"

static long long tag_rank(const std::string &t) {
    int n, a, b, c;
    char end;
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1 && n > 0) return n;
    if (sscanf(t.c_str(), "v%d.%d.%d%c", &a, &b, &c, &end) == 3 && a >= 0 && b >= 0 && c >= 0 && b < 4096 && c < 4096)
        return (1LL << 48) + ((long long)a << 24) + ((long long)b << 12) + c;
    return -1;
}

// "Beta 2" / "1.0.0" (with_word: "Version 1.0.0")
static std::string tag_label(const std::string &t, bool with_word) {
    int n;
    char end;
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1) return "Beta " + std::to_string(n);
    std::string v = t.size() > 1 && t[0] == 'v' ? t.substr(1) : t;
    return with_word ? "Version " + v : v;
}

static std::string g_update_tag;  // a newer release's tag (g_update_lock)
static pthread_mutex_t g_update_lock = PTHREAD_MUTEX_INITIALIZER;

static void *update_thread(void *) {
    std::string body;
    if (const char *t = getenv("LARECOMP_UPDATE_TAGS")) {  // (test) "beta_2,v1.0.0": these releases, no network
        for (const char *p = t; *p;) {
            const char *c = strchr(p, ',');
            body += "\"tag_name\": \"" + std::string(p, c ? c - p : strlen(p)) + "\"\n";
            p = c ? c + 1 : p + strlen(p);
        }
    } else {
#ifdef _WIN32
        const char *sr = getenv("SystemRoot");
        std::string curl = std::string(sr ? sr : "C:\\Windows") + "\\System32\\curl.exe";
#else
        std::string curl = "/usr/bin/curl";
#endif
        std::string out = std::string(rt_data_root()) + "/cache/releases.json";
        mkdir((std::string(rt_data_root()) + "/cache").c_str(), 0755);
        const char *av[] = {curl.c_str(), "-fsSL", "--max-time", "15", "-H", "Accept: application/vnd.github+json",
                            "-A", "LASRecomp/" LARECOMP_VERSION, RELEASES_URL, NULL};
        PlatProc p = plat_spawn(av, out.c_str(), false);
        if (!p || plat_proc_wait(p, true) != 0) { remove(out.c_str()); return NULL; }
        if (FILE *f = fopen(out.c_str(), "rb")) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0 && body.size() < (8u << 20)) body.append(buf, n);
            fclose(f);
        }
        remove(out.c_str());
    }
    std::string best;
    long long best_rank = tag_rank(LARECOMP_VERSION);
    for (size_t at = 0; (at = body.find("\"tag_name\"", at)) != std::string::npos;) {
        size_t q1 = body.find('"', body.find(':', at) + 1), q2 = q1 == std::string::npos ? q1 : body.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string tag = body.substr(q1 + 1, q2 - q1 - 1);
        if (tag_rank(tag) > best_rank) best_rank = tag_rank(tag), best = tag;
        at = q2;
    }
    if (!best.empty()) fprintf(stderr, "[launcher] update available: %s (this build %s)\n", best.c_str(), LARECOMP_VERSION);
    pthread_mutex_lock(&g_update_lock);
    g_update_tag = best;
    pthread_mutex_unlock(&g_update_lock);
    return NULL;
}

// MP4-04D: launcher-driven local preparation with visible bounded-stage progress.
// The Python child stays outside the GUI process and never opens a guest save.
#ifdef _WIN32
static pthread_mutex_t g_mp4_pick_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_mp4_selected_folder;
static std::string g_mp4_job_state = "Choose your local MP4 game folder to begin.";
static HANDLE g_mp4_job_process = NULL;
// AUD01-017: Prepare's process tree runs in a job that ends with the launcher (closing the window during Prepare no
// longer leaves Python / clang running), and a lock file in the status folder keeps a second Prepare from racing it
static HANDLE g_mp4_job_object = NULL, g_mp4_lock = INVALID_HANDLE_VALUE;
static std::wstring g_mp4_status_path;
static uint64_t g_mp4_status_poll = 0;
static uint64_t g_mp4_started_ms = 0;
static uint64_t g_mp4_finished_ms = 0;
static std::string g_mp4_stage = "SELECTING_FILES";
static std::string g_mp4_category = "NONE";
static unsigned g_mp4_units_done = 0, g_mp4_units_total = 0;

// MP4-UI-02: Prepare runs tools/mp4inspect/mp4_prepare.py (MSYS2 Python): it reuses whatever this PC already has and
// does only the missing steps, then writes mp4-game.txt in the data root (the game folder, the game DLL: main.c and
// check_game_files read it). Its status file: stage= / category= / units_done= / units_total= (ASCII, no paths).
static const char *mp4_stage_name(const std::string &s) {
    if (s == "SELECTING_FILES") return "Checking your files";
    if (s == "EXTRACTING_EXEFS") return "Extracting the game's code (ExeFS)";
    if (s == "IMPORTING_ROMFS") return "Importing the game data (RomFS, about 28 GB)";
    if (s == "GENERATING_CODE") return "Translating the game's code to C";
    if (s == "COMPILING_NATIVE") return "Compiling the game's code for Windows";
    if (s == "LINKING_ABI") return "Linking compiled units into the native Windows game library";
    if (s == "VALIDATING") return "Verifying compiled game library and activating installation";
    if (s == "READY") return "Ready to play";
    if (s == "BLOCKED") return "Preparation stopped";
    return "Starting";
}
// Six truthful preparation stages: 1 check, 2 import, 3 generate, 4 compile, 5 link & verify, 6 ready (post-validation).
static int mp4_active_stage(const std::string &s) {
    if (s == "EXTRACTING_EXEFS" || s == "IMPORTING_ROMFS") return 2;
    if (s == "GENERATING_CODE") return 3;
    if (s == "COMPILING_NATIVE") return 4;
    if (s == "LINKING_ABI" || s == "VALIDATING") return 5;
    if (s == "READY") return 6;
    return 1;
}
// What a stopped preparation means, and what to do (the helper's category)
static std::string mp4_failure_text(const std::string &c) {
    if (c == "NEED_UPDATED_FOLDER") return "That folder doesn't contain your game files. Choose a folder with your Switch 1 game + 1.1.0 update (.xci / .nsp + prod.keys), or extracted exefs and romfs.bin.";
    if (c == "INPUT_ENCRYPTED") return "These game files are encrypted. Place your Switch prod.keys in the same folder as your game and 1.1.0 update, or choose an extracted folder.";
    if (c == "KEYS_INVALID") return "Your prod.keys file is invalid or missing required keys (such as header_key). Dump prod.keys from your Switch again.";
    if (c == "KEYS_OUTDATED") return "Your prod.keys file is missing keys needed for Switch 1 v1.1.0 (dumped on older firmware). Dump prod.keys again from updated Switch firmware.";
    if (c == "TITLE_KEY_MISSING") return "No title key was found for this .nsp (no common ticket inside, and not listed in title.keys). Re-dump with a common ticket or place title.keys next to prod.keys.";
    if (c == "PERSONALIZED_TICKET") return "This .nsp has a personalized ticket tied to a single console. Re-dump with a common ticket, or place your title.keys next to prod.keys.";
    if (c == "MISSING_UPDATE") return "The 1.1.0 update is missing. Put the game and its 1.1.0 update in the same folder.";
    if (c == "MISSING_BASE_GAME") return "Only the update is there. Put the game and its 1.1.0 update in the same folder.";
    if (c == "NEED_ONE_GAME_ONE_UPDATE") return "The folder needs exactly one game file and one 1.1.0 update file (.xci or .nsp).";
    if (c == "WRONG_GAME") return "Those files are another game. MP4ReCOMP needs Metroid Prime 4: Beyond for Nintendo Switch (not the Switch 2 Edition).";
    if (c == "WRONG_GAME_VERSION") return "Those files aren't the supported version. MP4ReCOMP needs the Switch 1 game with update 1.1.0.";
    if (c == "PACKAGE_DAMAGED") return "An .xci or .nsp file is incomplete or damaged. Copy it again, or choose your extracted folder instead.";
    if (c == "PACKAGE_LAYOUT_UNSUPPORTED") return "Those .xci / .nsp files are stored in a way MP4ReCOMP can't read. Choose your extracted folder (exefs and romfs.bin) instead.";
    if (c == "INPUT_MISMATCH") return "The game files don't match the supported Switch 1 version 1.1.0, or they are damaged. Check exefs and romfs.bin.";
    if (c == "TOOLS_DAMAGED") return "The bundled preparation tools are missing or damaged. Restore the application files.";
    if (c == "INSTALL_NOT_WRITABLE") return "MP4ReCOMP cannot write to this folder (such as Program Files). Move the whole folder to a writable location like Documents or Games.";
    if (c == "GAME_DATA_DAMAGED") return "The installed game data is missing or damaged. Choose your game folder and run Prepare or Repair.";
    if (c == "DLL_IN_USE") return "The game library is in use by another process. Close any running copy of MP4ReCOMP and try again.";
    if (c == "CANCELLED") return "Preparation cancelled. Verified progress is kept so you can resume later.";
    if (c == "LOW_SPACE") return "More free space is needed to prepare the game.";
    if (c == "NEED_GAME_FOLDER") return "Nothing is prepared on this PC yet. Choose the folder with your game files first.";
    if (c == "PROD_KEYS_NOT_FOUND") return "These game files are encrypted, and no prod.keys file was found in the folder. Place your Switch prod.keys next to your game and 1.1.0 update, or choose an extracted folder.";
    if (c == "NO_GAME_PACKAGES") return "That folder has no .xci or .nsp files.";
    if (c == "COMPRESSED_PACKAGES") return "Those files are compressed (.xcz / .nsz), which isn't supported. Decompress to .xci / .nsp or choose an extracted folder.";
    if (c == "NEED_ONE_XCI_ONE_NSP_AND_PROD_KEYS")
        return "The folder needs one base game (.xci or .nsp), one 1.1.0 update (.nsp or .xci), and prod.keys.";
    if (c == "ROMFS_IMPORTER_MISSING") return "The game data importer is missing from this installation.";
    if (c == "ROMFS_IMPORT_FAILED" || c == "ROMFS_IMPORT_INCOMPLETE")
        return "Importing the game data failed. Check that the update is 1.1.0, then see the logs.";
    if (c == "EXEFS_EXTRACTOR_NOT_INSTALLED" || c == "EXEFS_EXTRACTION_FAILED" || c == "EXEFS_EXTRACTION_INCOMPLETE")
        return "Extracting the game's code failed. See the logs.";
    if (c == "GENERATOR_FAILED" || c == "GENERATED_CODE_NOT_VERIFIED") return "Translating the game's code failed. See the logs.";
    if (c == "NATIVE_COMPILE_FAILED" || c.rfind("ABI_", 0) == 0) return "Compiling the game's code failed. See the logs.";
    if (c == "MSYS2_TOOLCHAIN_MISSING" || c == "PYTHON_MISSING")
        return "MSYS2 (Python, clang, make) wasn't found in C:\\msys64. Install it, or set MSYS2_ROOT.";
    if (c == "GAME_FOLDER_NOT_FOUND") return "The chosen game folder can't be found any more. Choose it again.";
    if (c == "UNSAFE_GAME_FOLDER_LOCATION")
        return "Choose a game folder outside MP4ReCOMP's own folders (the program folder, source or preview).";
    if (c == "WORKSPACE_NOT_READY")
        return "This copy has no Prepare files: its prepare\\ folder is missing (or it isn't inside an MP4ReCOMP workspace).";
    if (c == "PREPARE_FILES_DAMAGED") return "This installation's prepare\\ files don't match their list. Copy MP4ReCOMP again.";
    if (c == "PYTHON_PACKAGES_MISSING")
        return "MSYS2's Python lacks the capstone, unicorn or lz4 package. See README-INSTALL.txt in the program folder.";
    if (c == "CPU_NEEDS_AVX2") return "Preparing needs a CPU with AVX2 (Intel 2013 / AMD 2015 or newer).";
    if (c == "PREPARE_ALREADY_RUNNING") return "Another Prepare is already running for this installation.";
    if (c == "PREPARE_START_FAILED") return "The preparation process couldn't be started. See the logs.";
    if (c == "INCOMPLETE_STATUS" || c == "PREPARE_HELPER_FAILED")
        return "Prepare's helper stopped with an error. See prepare-helper.log in the status folder.";
    if (c == "INTERNAL_IO_ERROR") return "Prepare couldn't read or write a file. See prepare.log in the status folder.";
    return "Preparation stopped (" + c + "). See the logs.";
}

static bool g_mp4_ready_now;  // Prepare just finished READY: the start screen checks the game files again
static bool g_mp4_folder_changed;  // User selected a new folder from Play or Settings > Game
static bool g_mp4_compile_view;    // Morph Ball preparation view is active
static bool g_mp4_compile_complete;  // Preparation validated READY; show completion pulse + Continue
static uint64_t g_mp4_complete_ms;   // Timestamp when completion pulse started
static bool g_mp4_test_compile;      // Test shot: LARECOMP_LAUNCHER_SHOT=<f>:compiling
static bool g_mp4_test_complete;     // Test shot: LARECOMP_LAUNCHER_SHOT=<f>:complete
static int g_mp4_test_stage;         // Test shot: 1=linking, 2=validating (UIX-03)
static void SDLCALL mp4_picked_folder(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_mp4_pick_lock);
    g_mp4_selected_folder = files[0];
    g_mp4_folder_changed = true;
    pthread_mutex_unlock(&g_mp4_pick_lock);
}

static std::wstring mp4_utf16(const std::string &s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, NULL, 0);
    if (!n) return L"";
    std::wstring result((size_t)n, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, &result[0], n)) return L"";
    result.pop_back();
    return result;
}

static std::wstring mp4_quote_arg(const std::wstring &s) {
    std::wstring q = L"\"";
    size_t slashes = 0;
    for (wchar_t c : s) {
        if (c == L'\\') { slashes++; continue; }
        if (c == L'"') { q.append(slashes * 2 + 1, L'\\'); q.push_back(c); slashes = 0; continue; }
        q.append(slashes, L'\\'); slashes = 0; q.push_back(c);
    }
    q.append(slashes * 2, L'\\');
    q += L'"';
    return q;
}

static std::filesystem::path mp4_workspace_path() {
    wchar_t exe[32768];
    DWORD n = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof exe / sizeof exe[0]));
    if (!n || n >= sizeof exe / sizeof exe[0]) return {};
    std::filesystem::path installed(exe);
    if (installed.parent_path().parent_path().filename() != L"preview") return {};  // (preview\<any>\mp4recomp.exe)
    return installed.parent_path().parent_path().parent_path();
}
// AUD01-002B (CODE-AUDIT-01E): an installation anywhere - the program's folder with prepare\manifest.json (made by
// tools/mp4inspect/mp4_make_install.py): Prepare's scripts in prepare\src, its work, game data and status under
// prepare\. A copy inside the dev workspace (preview\<any>\) keeps using the workspace, as before.
static std::filesystem::path mp4_install_path() {
    wchar_t exe[32768];
    DWORD n = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof exe / sizeof exe[0]));
    if (!n || n >= sizeof exe / sizeof exe[0]) return {};
    std::filesystem::path dir = std::filesystem::path(exe).parent_path();
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / L"prepare" / L"manifest.json", ec) ? dir : std::filesystem::path();
}
// (Run 208e) Prepare's status folder - prepare.log, prepare-helper.log, launcher-status.txt - for Diagnostics: the
// workspace's stage\MP4-UI-02, or prepare\status in an installation (as mp4_start_experiment). Empty when neither.
static std::filesystem::path mp4_prepare_status_dir() {
    if (!mp4_install_path().empty()) return mp4_install_path() / L"prepare" / L"status";
    std::filesystem::path root = mp4_workspace_path();
    if (!root.empty()) return root / L"stage" / L"MP4-UI-02";
    root = mp4_install_path();
    if (root.empty()) return root;
    return root / L"prepare" / L"status";
}
#ifdef _WIN32
#include "diagnostics.h"
// Copy launcher-owned inputs before dispatch. Never read live settings on a worker.
static __attribute__((used)) bool mp4_diag_request(mp4diag::Request *r, mp4diag::Scope scope) {
    if (!r) return false;
    r->scope = scope;
    r->aa = g_settings.mp4_upscale;
    r->af = g_settings.aniso_level;
    r->screen = g_settings.screen_mode;
    r->hdr = g_settings.hdr;
    r->fifo = g_settings.present_fifo;
    DWORD n = GetModuleFileNameW(nullptr, r->install, mp4diag::MaxPath);
    if (!n || n >= mp4diag::MaxPath) return false;
    wchar_t *leaf = wcsrchr(r->install, L'\\');
    if (!leaf) return false;
    *leaf = 0;
    const char *data_root = rt_data_root();
    r->data[0] = 0;
    if (data_root && *data_root) {
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data_root, -1, r->data, mp4diag::MaxPath)) {
            if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, data_root, -1, r->data, mp4diag::MaxPath))
                r->data[0] = 0;
        }
        for (wchar_t *p = r->data; *p; ++p) if (*p == L'/') *p = L'\\';
    }
    // Avoid the launcher's filesystem probe here. A portable install can fail before
    // even its manifest is present. The worker validates each directory on open.
    auto workspace = mp4_workspace_path();
    bool prep_ok = workspace.empty()
        ? mp4diag::join(r->prepare, r->install, L"prepare\\status")
        : mp4diag::join(r->prepare, workspace.c_str(), L"stage\\MP4-UI-02");
    if (prep_ok) {
        for (wchar_t *p = r->prepare; *p; ++p) if (*p == L'/') *p = L'\\';
    }
    return prep_ok;
}
#endif
#include "diag_ui.h"
static void mp4_release_job(void) {
    if (g_mp4_job_object) CloseHandle(g_mp4_job_object), g_mp4_job_object = NULL;
    if (g_mp4_lock != INVALID_HANDLE_VALUE) CloseHandle(g_mp4_lock), g_mp4_lock = INVALID_HANDLE_VALUE;
}
static bool mp4_start_blocked(const char *category) {  // (AUD01-017: every failure to start shows on the Play card)
    g_mp4_stage = "BLOCKED", g_mp4_category = category;
    g_mp4_job_state = mp4_failure_text(g_mp4_category);
    fprintf(stderr, "[launcher] prepare: BLOCKED %s\n", category);
    mp4_release_job();
    return false;
}
#include "install_ui.h"

static bool mp4_start_experiment(const char *mode = "prepare") {
    if (g_mp4_job_process) return false;
    snprintf(g_mp4_mode, sizeof g_mp4_mode, "%s", (mode && *mode) ? mode : "prepare");
    mp4_preflight_reset();
    std::string selected;
    pthread_mutex_lock(&g_mp4_pick_lock);
    selected = g_mp4_selected_folder;
    pthread_mutex_unlock(&g_mp4_pick_lock);
    const std::wstring selected_w = mp4_utf16(selected);
    auto root = mp4_install_path();
    bool install = !root.empty();
    if (install && !mp4_check_install_writable()) {
        g_mp4_writable = false;
        return mp4_start_blocked("INSTALL_NOT_WRITABLE");
    }
    if (!install) root = mp4_workspace_path();
    if (root.empty()) return mp4_start_blocked("WORKSPACE_NOT_READY");
    std::filesystem::path helper = install ? root / L"prepare" / L"src" / L"tools" / L"mp4inspect" / L"mp4_prepare.py"
                                           : root / L"source" / L"tools" / L"mp4inspect" / L"mp4_prepare.py";
    std::filesystem::path stage = install ? root / L"prepare" / L"status" : root / L"stage" / L"MP4-UI-02";
    std::filesystem::path python = L"C:\\msys64\\ucrt64\\bin\\python.exe";
    wchar_t *override_root = _wgetenv(L"MSYS2_ROOT");
    if (install) python = root / L"tools" / L"python" / L"python.exe";
    else if (override_root && *override_root) python = std::filesystem::path(override_root) / L"ucrt64" / L"bin" / L"python.exe";
    if (install && !std::filesystem::is_regular_file(python)) return mp4_start_blocked("TOOLS_DAMAGED");
    if (!std::filesystem::is_regular_file(helper) || !std::filesystem::is_regular_file(python))
        return mp4_start_blocked(std::filesystem::is_regular_file(helper) ? "PYTHON_MISSING" : "WORKSPACE_NOT_READY");
    std::error_code err;
    std::filesystem::create_directories(stage, err);
    if (err) { mp4_start_blocked("PREPARE_START_FAILED"); g_mp4_job_state = "Can't create the status folder."; return false; }
    // AUD01-017: one Prepare at a time (the lock is the open handle: it goes when this process does, even on a crash)
    g_mp4_lock = CreateFileW((stage / L"prepare.lock").c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (g_mp4_lock == INVALID_HANDLE_VALUE)
        return mp4_start_blocked(GetLastError() == ERROR_SHARING_VIOLATION ? "PREPARE_ALREADY_RUNNING" : "PREPARE_START_FAILED");
    g_mp4_status_path = (stage / L"launcher-status.txt").wstring();
    // Prevent stale data from an earlier run appearing as this run's progress.
    std::filesystem::remove(std::filesystem::path(g_mp4_status_path), err);
    if (err) { mp4_start_blocked("PREPARE_START_FAILED"); g_mp4_job_state = "Cannot reset preparation status file."; return false; }
    g_mp4_stage = "SELECTING_FILES";
    g_mp4_category = "NONE";
    g_mp4_units_done = g_mp4_units_total = 0;
    g_mp4_finished_ms = 0;
    std::filesystem::path pointer = std::filesystem::current_path(err) / L"mp4-game.txt";  // (the data root)
    std::wstring command = mp4_quote_arg(python.wstring()) + L" -B " + mp4_quote_arg(helper.wstring()) +
        (install ? L" --install " : L" --workspace ") + mp4_quote_arg(root.wstring()) +
        (install ? L" --mode " + mp4_utf16(g_mp4_mode) : L"") +
        (selected_w.empty() ? L"" : L" --selected " + mp4_quote_arg(selected_w)) +
        L" --status " + mp4_quote_arg(g_mp4_status_path) +
        L" --pointer " + mp4_quote_arg(pointer.wstring());
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    // Run 206: the helper's own output (a Python error before it writes prepare.log) goes to prepare-helper.log in the
    // status folder; only that one handle is inherited (PROC_THREAD_ATTRIBUTE_HANDLE_LIST). (No new std templates here:
    // the program exports every symbol, so a new instantiation would change its import library - Run 207.)
    SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
    const std::wstring helper_log_path = stage.wstring() + L"\\prepare-helper.log";
    HANDLE helper_log = CreateFileW(helper_log_path.c_str(), FILE_APPEND_DATA,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, OPEN_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, NULL);
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    alignas(16) static unsigned char attr_mem[256];  // (one attribute: ~48 bytes on x64; one Prepare at a time)
    SIZE_T attr_size = 0;
    if (helper_log != INVALID_HANDLE_VALUE) {
        InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
        if (attr_size > sizeof attr_mem) attr_size = 0;  // (too big: start without the redirect)
        si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attr_mem;
        const bool attr_ready = attr_size && InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size);
        if (attr_ready &&
            UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &helper_log,
                                      sizeof helper_log, NULL, NULL)) {
            si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = NULL;
            si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = helper_log;
        } else {
            if (attr_ready) DeleteProcThreadAttributeList(si.lpAttributeList);
            si.lpAttributeList = NULL;
            CloseHandle(helper_log), helper_log = INVALID_HANDLE_VALUE;
        }
    }
    PROCESS_INFORMATION pi = {};
    BOOL started = CreateProcessW(python.c_str(), mutable_command.data(), NULL, NULL, si.lpAttributeList != NULL,
                                  CREATE_NO_WINDOW | CREATE_SUSPENDED |
                                      (si.lpAttributeList ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                  NULL, root.c_str(), &si.StartupInfo, &pi);
    DWORD start_error = started ? 0 : GetLastError();
    if (si.lpAttributeList) DeleteProcThreadAttributeList(si.lpAttributeList);
    if (helper_log != INVALID_HANDLE_VALUE) CloseHandle(helper_log);  // (the child keeps its copy)
    if (!started) {
        fprintf(stderr, "[launcher] prepare: could not start python.exe (error %lu)\n", (unsigned long)start_error);
        return mp4_start_blocked("PREPARE_START_FAILED");
    }
    // AUD01-017: kill-on-close job (as plat_spawn's helpers): the launcher's exit ends Prepare and everything it started
    g_mp4_job_object = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!g_mp4_job_object || !SetInformationJobObject(g_mp4_job_object, JobObjectExtendedLimitInformation, &li, sizeof li) ||
        !AssignProcessToJobObject(g_mp4_job_object, pi.hProcess)) {
        fprintf(stderr, "[launcher] prepare: could not supervise the process tree (error %lu); running without a job\n",
                GetLastError());
        if (g_mp4_job_object) CloseHandle(g_mp4_job_object);
        g_mp4_job_object = NULL;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_mp4_job_process = pi.hProcess;
    g_mp4_job_state = mp4_stage_name("SELECTING_FILES");
    fprintf(stderr, "[launcher] prepare: started (%s)\n", selected.empty() ? "no folder chosen" : rt_redact(selected.c_str()));
    g_mp4_started_ms = SDL_GetTicks();
    g_mp4_status_poll = g_mp4_started_ms + 250;
    return true;
}

// Read status after the child exits too: a warm-cache run can finish before
// the 250 ms first poll and otherwise leave a misleading 0/5 display.
static bool mp4_read_experiment_status() {
    std::ifstream input{std::filesystem::path(g_mp4_status_path)};
    std::string first, second, third, fourth;
    if (!input || !std::getline(input, first) || !std::getline(input, second) ||
        !std::getline(input, third) || !std::getline(input, fourth)) return false;
    auto safe = [](const std::string &line) {
        return !line.empty() && line.size() <= 96 &&
            std::all_of(line.begin(), line.end(), [](unsigned char c) {  // (Run 208: the keys are lowercase - stage=)
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '=';
            });
    };
    if (!safe(first) || !safe(second) || !safe(third) || !safe(fourth) ||
        first.rfind("stage=", 0) != 0 || second.rfind("category=", 0) != 0 ||
        third.rfind("units_done=", 0) != 0 || fourth.rfind("units_total=", 0) != 0)
        return false;
    unsigned done = 0, total = 0;
    if (sscanf(third.c_str(), "units_done=%u", &done) != 1 ||
        sscanf(fourth.c_str(), "units_total=%u", &total) != 1 ||
        done > total || total > 100000) return false;
    g_mp4_stage = first.substr(6);
    g_mp4_category = second.substr(9);
    g_mp4_units_done = done;
    g_mp4_units_total = total;
    g_mp4_job_state = mp4_stage_name(g_mp4_stage);
    return true;
}
static void mp4_poll_experiment() {
    if (!g_mp4_job_process) return;
    const uint64_t now = SDL_GetTicks();
    if (now >= g_mp4_status_poll) {
        g_mp4_status_poll = now + 500;
        mp4_read_experiment_status();
    }
    DWORD code = STILL_ACTIVE;
    if (GetExitCodeProcess(g_mp4_job_process, &code) && code != STILL_ACTIVE) {
        // Always read the final status before closing the child process handle.
        bool final_status = mp4_read_experiment_status();
        g_mp4_finished_ms = now;
        if (!final_status || (g_mp4_stage == "READY" && code != 0) || (g_mp4_stage != "READY" && g_mp4_stage != "BLOCKED")) {
            g_mp4_stage = "BLOCKED";
            g_mp4_category = "INCOMPLETE_STATUS";
        }
        if (g_mp4_stage == "BLOCKED") g_mp4_job_state = mp4_failure_text(g_mp4_category);
        if (g_mp4_stage == "READY") g_mp4_ready_now = true;
        fprintf(stderr, "[launcher] prepare: %s %s (exit %lu)\n", g_mp4_stage.c_str(), g_mp4_category.c_str(), (unsigned long)code);
        CloseHandle(g_mp4_job_process);
        g_mp4_job_process = NULL;
        mp4_release_job();
        mp4_health_refresh();
    }
}
#endif

// ------------------------------------------------------------------ pictures (launcher art)
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#include "../../third_party/stb/stb_image.h"

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs

static bool file_exists(const std::string &p) {
    // MP4-UI-02: std::filesystem (UTF-8 paths, files past 4 GB such as the 28 GB romfs.bin) rather than stat()
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::u8path(p), ec);
}

// The main module's build id (false: no such file)
static bool read_build_id(const std::string &main_path, uint8_t id[8]) {
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return false;
    memset(id, 0, 8);
    fseek(f, 0x40, SEEK_SET);
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    return n == 8;
}

// The copied game files alone ("" = there), without the game code built from them
static std::string check_copied_files(const std::string &root) {
    uint8_t id[8];
    if (!read_build_id(root + "/exefs/main", id)) return "No game files";
    if (!build_version(id)) return "Wrong game version";
    // (the game data: romfs.bin - Pokémon Z-A's packages, read by zaimport - or the copied romfs/ folder, which
    // runtime/services/fs.c serves itself)
    if (!file_exists(root + "/romfs.bin") && !file_exists(root + (build_is_za(id) ? "/romfs" : "/romfs/region_common")))
        return "Game data missing";
    return "";
}

// "Nintendo Switch · v2.0.0" under the status line: the set-up files' version
static std::string game_version(const std::string &root) {
    uint8_t id[8];
    const char *v = read_build_id(root + "/exefs/main", id) ? build_version(id) : NULL;
    return v ? v : "?";
}

// MP4-UI-02 (runtime/main.c): mp4-game.txt in the data root, written by Prepare - the game folder and the game DLL
extern "C" bool mp4_game_pointer(char *game, size_t game_size, char *dll, size_t dll_size);
extern "C" bool gamelib_dll_matches(const char *lib, const char *game_dir);

// "" = ready to play, else what is wrong
static std::string check_game_files(const std::string &root) {
    std::string why = check_copied_files(root);
    if (!why.empty()) return why;
    char game[1100], dll[1100];
    if (!mp4_game_pointer(game, sizeof game, dll, sizeof dll) || !file_exists(dll)) return "Game code not built yet";
    if (!gamelib_dll_matches(dll, root.c_str())) return "Game code needs updating (click Prepare)";
    return "";
}

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/ (or Pokémon Z-A's .xci / .nsp packages,
// read by zaimport into exefs/ and romfs.bin). They're copied into the data root (APFS clones / hard links where the
// file system allows); the game reads romfs/ in place (runtime/services/fs.c).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// Setup failures: a short headline and what to do next (also LARECOMP_LAUNCHER_SHOT=<f>:fail<1-8>, screenshots). The
// job line keeps the English (the log, tests); the start screen shows fail_head / fail_hint in its language.
enum { FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_KEYS, FAIL_IMPORT };
static int g_fail;                 // the last failure's kind (0: none)
static std::string g_fail_detail;  // (from zaimport or the check: technical, as it came)
static const char *fail_head(int k, bool pt) {
    static const char *const en[] = {"", "No game files found in that folder", "Those files can't be used",
                                     "Setup didn't finish", "Wrong version of the game", "Game files incomplete",
                                     "The game code didn't build", "Key file not found",
                                     "The game couldn't be read from your files"};
    static const char *const ptb[] = {"", "Nenhum arquivo do jogo nessa pasta", "Esses arquivos não servem",
                                      "A preparação não terminou", "Versão errada do jogo", "Arquivos do jogo incompletos",
                                      "O código do jogo não compilou", "prod.keys não encontrado",
                                      "Não deu para ler o jogo dos seus arquivos"};
    return k >= 1 && k <= 8 ? (pt ? ptb : en)[k] : "";
}
static const char *fail_hint(int k, bool pt) {
    static const char *const en[] = {
        "",
        "Choose the folder with your Pok\xc3\xa9mon Legends Z-A game extracted (exefs and romfs folders).",
        "Pok\xc3\xa9mon Legends Z-A's base game isn't among those files. Choose the folder with your own dump.",
        "Make sure there's about 12 GB free and try again.",
        "ZA Recomp runs versions 1.0.0, 2.0.0 and 2.0.2 of the game (base game, or base game + the 2.0.0 or 2.0.2 "
        "update).",
        "Some files are missing. Choose the folder again; if it happens again, dump the game again.",
        "Make sure there's about 4 GB free and try again. If it keeps happening, report it on GitHub.",
        "Choose the folder with your game extracted (exefs and romfs folders).",
        "The full reason is in " MP4_HOST_STEM ".log next to the program."};
    static const char *const ptb[] = {
        "",
        "Escolha a pasta com o seu Pokémon Legends Z-A extraído (pastas exefs e romfs), ou com o seu dump (.xci / .nsp) "
        "e o seu prod.keys.",
        "O jogo base de Pokémon Legends Z-A não está entre esses arquivos. Escolha a pasta com o seu próprio dump.",
        "Veja se há uns 12 GB livres e tente de novo.",
        "O ZA Recomp roda as versões 1.0.0, 2.0.0 e 2.0.2 do jogo (jogo base, ou jogo base + atualização 2.0.0 ou 2.0.2).",
        "Faltam arquivos. Escolha a pasta de novo; se acontecer outra vez, faça o dump do jogo de novo.",
        "Veja se há uns 4 GB livres e tente de novo. Se continuar, avise no GitHub.",
        "Coloque o prod.keys (e o title.keys) do seu próprio Switch na pasta dos arquivos do jogo. Qualquer nome serve "
        "(prod.keys.txt, keys.txt...): ele é reconhecido pelo conteúdo.",
        "O motivo completo está no " MP4_HOST_STEM ".log, ao lado do programa."};
    return k >= 1 && k <= 8 ? (pt ? ptb : en)[k] : "";
}
static void set_failure(int k, const std::string &detail = "") {
    if (k < 1 || k > 8) return;
    g_fail = k, g_fail_detail = detail;
    set_job(fail_head(k, false), true, detail.empty() ? fail_hint(k, false) : detail + "\n" + fail_hint(k, false));
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// The importer stores DLC as aoc/<16 hex digit content ID>.bin. An empty aoc/
// directory alone is not evidence of installed DLC. Keep this check read-only,
// cache it briefly so the Play screen does not stat folders every frame, and
// refresh after a game-folder change or a return from the game.
static bool dlc_installed(const std::string &root) {
    static std::string last_root;
    static uint64_t last_check;
    static bool present;
    uint64_t now = SDL_GetTicks();
    if (root != last_root || !last_check || now - last_check >= 2000) {
        last_root = root;
        last_check = now;
        present = false;
        std::string dir_path = root + "/aoc";
        if (DIR *d = opendir(dir_path.c_str())) {
            while (const struct dirent *e = readdir(d)) {
                const char *name = e->d_name;
                if (strlen(name) != 20 || strcmp(name + 16, ".bin") != 0) continue;
                bool hex_id = true;
                for (int i = 0; i < 16; i++)
                    if (!isxdigit((unsigned char)name[i])) { hex_id = false; break; }
                if (!hex_id) continue;
                struct stat st;
                if (stat((dir_path + "/" + name).c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                    present = true;
                    break;
                }
            }
            closedir(d);
        }
    }
    return present;
}

// exefs: the folder with main and main.npdm; romfs: the folder with region_common (Link's Awakening's data root) or
// arc/data.trpfs (Pokémon Z-A's: its packs). Found in the picked folder or a few levels below it (some folder layouts
// nest them).
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, bool &unusable) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && (is_dir(dir + "/region_common") || file_exists(dir + "/arc/data.trpfs"))) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") unusable = true;
        if (n != "region_common" && n != "arc" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, unusable);
}

static bool build_id_ok(const std::string &main_path) {
    uint8_t id[8];
    return read_build_id(main_path, id) && build_version(id);
}

// ------------------------------------------------------------------ Z-A: the player's packages -> game files
// Game packages (.xci / .nsp) in the picked folder or a few levels below it
// (compressed: .nsz / .xcz seen - NSZ's compressed packages, not readable here)
static void find_packages(const std::string &dir, int depth, std::vector<std::string> &out, int &compressed) {
    if (depth > 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
        else if (ext == ".xci" || ext == ".nsp") out.push_back(dir + "/" + n);
        else if (ext == ".nsz" || ext == ".xcz") compressed++;
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_packages(s, depth + 1, out, compressed);
}

// The player's keys files, told apart by what is in them, whatever they are named (prod.keys, prod.keys.txt - Windows'
// hidden extensions -, "prod (1).keys", keys.txt...): a file named *.keys / *.key / *.txt (under 1 MB) is
// KEYS_PROD with a header_key line, KEYS_TITLE when its lines are "<rights id> = <title key>" (32 hex digits each).
enum { KEYS_NONE, KEYS_PROD, KEYS_TITLE };
static bool keys_file_name(std::string n) {
    for (auto &ch : n) ch = (char)tolower((unsigned char)ch);
    auto ends = [&](const char *x) { size_t k = strlen(x); return n.size() > k && !n.compare(n.size() - k, k, x); };
    return ends(".keys") || ends(".key") || ends(".txt");
}
static bool hex32(const std::string &s) {
    if (s.size() != 32) return false;
    for (char c : s)
        if (!isxdigit((unsigned char)c)) return false;
    return true;
}
static int keys_kind(const std::string &path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (1 << 20)) return KEYS_NONE;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return KEYS_NONE;
    std::string s((size_t)st.st_size, 0);
    s.resize(fread(&s[0], 1, s.size(), f));
    fclose(f);
    for (auto &ch : s) ch = (char)tolower((unsigned char)ch);
    if (s.find("header_key") != std::string::npos) return KEYS_PROD;
    int title = 0;
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find('\n', at);
        if (end == std::string::npos) end = s.size();
        std::string line;
        for (size_t i = at; i < end; i++)
            if (!isspace((unsigned char)s[i])) line += s[i];
        size_t eq = line.find('=');
        if (eq != std::string::npos && hex32(line.substr(0, eq)) && hex32(line.substr(eq + 1))) title++;
        at = end + 1;
    }
    return title ? KEYS_TITLE : KEYS_NONE;
}

// A keys file of that kind in dir (prod.keys / title.keys first), "" if none. bad: a keys-named file that is neither
// (for the error: the player sees which file was looked at).
static std::string keys_in_dir(const std::string &dir, int kind, std::string *bad) {
    std::string named = dir + (kind == KEYS_PROD ? "/prod.keys" : "/title.keys");
    if (keys_kind(named) == kind) return named;
    DIR *d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> names;
    while (struct dirent *e = readdir(d))
        if (e->d_name[0] != '.' && keys_file_name(e->d_name)) names.push_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto &n : names) {
        int k = keys_kind(dir + "/" + n);
        if (k == kind) return dir + "/" + n;
        if (k == KEYS_NONE && bad && bad->empty()) *bad = n;
    }
    return "";
}

// The player's prod.keys: in the picked folder (or a few levels below it), next to the app (keys/), or where emulators
// keep them
static std::string find_keys(const std::string &src, std::string *bad) {
    std::vector<std::string> stack = {src, src + "/keys"};
    for (int depth = 0; depth < 3; depth++) {
        std::vector<std::string> next;
        for (auto &dir : stack) {
            std::string k = keys_in_dir(dir, KEYS_PROD, bad);
            if (!k.empty()) return k;
            DIR *d = opendir(dir.c_str());
            if (!d) continue;
            while (struct dirent *e = readdir(d)) {
                std::string n = e->d_name;
                if (n[0] != '.' && is_dir(dir + "/" + n)) next.push_back(dir + "/" + n);
            }
            closedir(d);
        }
        std::sort(next.begin(), next.end());
        stack.swap(next);
    }
    std::vector<std::string> dirs = {src + "/..", "keys", "."};
    if (const char *a = getenv("APPDATA")) {
        dirs.push_back(std::string(a) + "/Ryujinx/system");
        dirs.push_back(std::string(a) + "/yuzu/keys");
    }
    if (const char *h = getenv("USERPROFILE")) dirs.push_back(std::string(h) + "/.switch");
    if (const char *h = getenv("HOME")) dirs.push_back(std::string(h) + "/.switch");
    for (auto &d : dirs) {
        std::string k = keys_in_dir(d, KEYS_PROD, NULL);
        if (!k.empty()) return k;
    }
    return "";
}

// title.keys (only needed for packages without their tickets): next to prod.keys or in the picked folder
static std::string find_title_keys(const std::string &src, const std::string &prod) {
    std::string dir = prod.substr(0, prod.find_last_of("/\\"));
    std::string k = keys_in_dir(dir, KEYS_TITLE, NULL);
    return k.empty() ? keys_in_dir(src, KEYS_TITLE, NULL) : k;
}

static std::atomic<unsigned long long> g_done, g_total;  // (progress: below)
static bool g_import_mode;                               // Z-A packages: the bar is the import, then the build

// zaimport (tools/zaimport, shipped as zaimport/zaimport.exe) writes <root>/exefs, romfs.bin, aoc/; its progress
// lines ("progress <done> <total>") go to the bar, its last line is the reason when it fails
static bool import_packages(const std::vector<std::string> &pkgs, const std::string &keys, const std::string &title_keys,
                            std::string &err) {
    char tool[1100];
    if (!rt_resource("zaimport/zaimport" PLAT_EXE_SUFFIX, "build/zaimport/zaimport" PLAT_EXE_SUFFIX,
                     tool, sizeof tool)) {
        err = "the game file importer is missing from this copy of ZA Recomp";
        return false;
    }
    std::string log = g_root + "/import.log";
    std::vector<const char *> argv = {tool};
    if (!title_keys.empty()) argv.push_back("--title-keys"), argv.push_back(title_keys.c_str());
    argv.push_back(keys.c_str());
    argv.push_back(g_root.c_str());
    for (auto &p : pkgs) argv.push_back(p.c_str());
    argv.push_back(NULL);
    PlatProc p = plat_spawn(argv.data(), log.c_str(), false);
    if (!p) { err = "the game file importer didn't start"; return false; }
    int r;
    char last[512] = "";
    for (;;) {
        r = plat_proc_wait(p, false);
        FILE *f = fopen(log.c_str(), "rb");
        if (f) {  // the newest progress line
            char buf[4096];
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
            size_t k = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[k] = 0;
            while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
            char *nl = strrchr(buf, '\n');
            snprintf(last, sizeof last, "%s", nl ? nl + 1 : buf);
            unsigned long long d, t;
            const char *pl = NULL;
            for (const char *q = strstr(buf, "progress "); q; q = strstr(q + 1, "progress ")) pl = q;
            if (pl && sscanf(pl, "progress %llu %llu", &d, &t) == 2) g_total = t, g_done = d;
        }
        if (r >= 0) break;
        SDL_Delay(100);
    }
    fprintf(stderr, "[launcher] zaimport: exit %d, %s\n", r, last);
    if (r != 0) {
        err = !strncmp(last, "error: ", 7) ? last + 7 : last;
        return false;
    }
    remove(log.c_str());
    return true;
}

// Pokémon Z-A's button icons redrawn for the keyboard and the controllers (textures/prompts/<style>/, the one
// runtime/hle/pl.c picks at boot) from the player's own game files by zaprompts (tools/za/prompt_textures.py frozen,
// with ooz: GPLv3, a program of its own; ooz's source is no longer in this repository - CODE-AUDIT-01E, AUD01-003). Each icon names the key or button bound
// to its input, so they are made for one set of bindings: textures/prompts/.made holds the stamp they were made for
// (PROMPTS_VERSION + a hash of the bindings), and they are made again when it differs - at the setup (waited for: the
// first boot has them), at a boot (runtime/main.c: a set-up copy skips this screen) and right after a rebind in the
// Controls tab (both in the background: from the next start). zaprompts --install draws them into textures/prompts.new
// and swaps that in whole itself (a game never sees half a set). Up to 3 tries per stamp (textures/prompts.tried):
// failing leaves the game's own icons. Log: textures/prompts.log.
#define PROMPTS_VERSION "3"
static std::atomic<bool> g_prompts_busy{false};
static PlatProc g_prompts_proc;  // (the one left running: a newer rebind ends it and starts over)
static std::string prompts_stamp(void) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](const void *p, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    };
    mix(g_bind_pad, sizeof g_bind_pad);
    mix(g_bind_key, sizeof g_bind_key);
    char s[48];
    snprintf(s, sizeof s, "%s-%016llx", PROMPTS_VERSION, (unsigned long long)h);
    return s;
}
// a marker file holding this stamp, and (textures/prompts.tried: "<stamp> <tries>") its count
static bool prompts_marked(const char *path, int *tries = NULL) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char v[48] = "";
    int n = 0;
    bool ok = fscanf(f, "%47s %d", v, &n) >= 1 && prompts_stamp() == v;
    fclose(f);
    if (tries) *tries = ok ? n : 0;
    return ok;
}
// (3 tries: a game closed before zaprompts is done may end it with the process)
static bool prompts_wanted(void) {
    char tool[1100];
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    return rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool) &&
           file_exists(g_root + "/romfs.bin") && !prompts_marked("textures/prompts/.made") && tries < 3;
}
// wait: until made (the setup), else started and left running (a boot, a rebind)
static bool make_prompts(bool wait) {
    char tool[1100];
    if (g_prompts_busy.exchange(true)) return false;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool)) {
        g_prompts_busy = false;
        return false;
    }
    if (g_prompts_proc && plat_proc_wait(g_prompts_proc, false) < 0) plat_proc_kill(g_prompts_proc);  // (made for old bindings)
    g_prompts_proc = 0;
    mkdir("textures", 0755);
    std::string stamp = prompts_stamp();
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    if (FILE *f = fopen("textures/prompts.tried", "wb")) fprintf(f, "%s %d", stamp.c_str(), tries + 1), fclose(f);
    std::string romfs = g_root + "/romfs.bin";
    const char *ini = getenv("LARECOMP_SETTINGS");  // (as runtime/settings.c: the bindings the icons name)
    if (!ini || !*ini) ini = "larecomp.ini";
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--settings", ini, "--mods", "mods", "--out", "textures/prompts",
                          "--install", stamp.c_str(), NULL};
    PlatProc p = plat_spawn(argv, "textures/prompts.log", false);
    if (!wait || !p) {
        fprintf(stderr, "[launcher] button icons: %s\n", p ? "being made (zaprompts, textures/prompts.log)" : "zaprompts didn't start");
        g_prompts_proc = p;
        g_prompts_busy = false;
        return p != 0;
    }
    int r = plat_proc_wait(p, true);
    fprintf(stderr, "[launcher] button icons: %s (zaprompts exit %d; textures/prompts.log)\n", r == 0 ? "made" : "not made", r);
    g_prompts_busy = false;
    return r == 0;
}
// runtime/main.c, a set-up copy booting straight into the game: the icons made in the background if they never were,
// or were made for other bindings
extern "C" void launcher_prompts_kick(const char *root) {
    g_root = root;
    settings_load();  // (the bindings: the boot loads them later, runtime/main.c boot)
    if (prompts_wanted()) make_prompts(false);
}
// runtime/ui/controls_ui.mm, a binding changed (larecomp.ini saved): the icons made again for it, from the next start
extern "C" void launcher_prompts_refresh(void) {
    if (!g_root.empty() && prompts_wanted()) make_prompts(false);
}

// progress (the overlay's bar): the romfs copy, then the image build - each about the size of romfs/ (g_done, g_total)
// The bar: copying and the data image are the first tenth, building the game code (runtime/gamebuild.c) the rest
static unsigned long long g_phase_base;
static std::atomic<float> g_build_frac{-1};  // -1: not building
static std::atomic<bool> g_cancel_build{false};  // (the Play page's Cancel while compiling)
static bool build_cancelled(void) { return g_cancel_build.load(); }
static bool g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static void setup_progress(uint64_t done, uint64_t) { g_done = g_phase_base + done; }
static void build_progress(double f, const char *step) {
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
}
static float extract_progress(void) {
    unsigned long long t = g_total, d = g_done;
    float pre = g_import_mode ? 0.25f : 0.1f;  // (Z-A: reading the packages is a quarter of it)
    float b = g_build_frac, f = b >= 0 ? (g_copy_skipped ? b : pre + (1 - pre) * b) : t ? pre * (float)((double)d / (double)t) : 0;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so)
static bool build_game_code(void) {
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    GameBuildOpts o = {build_progress, cores < ram_gb - 2 ? cores : ram_gb - 2 > 1 ? ram_gb - 2 : 1, build_cancelled};
    char why[256] = "";
    g_build_frac = 0;
    bool ok = gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (!ok) {
        fprintf(stderr, "[launcher] game code: %s\n", why);
        if (g_cancel_build) set_job("Compilation cancelled. Completed files are kept.");
        else set_failure(FAIL_BUILD, gamebuild_killed() ? why : "");
    }
    return ok;
}

static void *extract_thread(void *) {
    // MP4-00A hard gate: the unported ZA import paths can delete/rewrite copied game data.
    // Do not let any background job import, overwrite, or build game files in this stage.
    set_job("MP4-00A bootstrap: game import is disabled until MP4-01.", true);
    return NULL;
    std::string src;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    pthread_mutex_unlock(&g_lock);
    g_done = 0, g_total = 0, g_phase_base = 0, g_build_frac = -1, g_copy_skipped = false, g_import_mode = false;
    g_fail = 0, g_fail_detail.clear();
    g_cancel_build = false;
    std::string exefs, romfs;
    std::vector<std::string> pkgs;
    bool unusable = false;  // (game packages rather than its files)
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        g_copy_skipped = true;
        if (!build_game_code()) goto done;
        goto check;
    }
    set_job("Looking for the game files...");
    find_game(src, 0, exefs, romfs, unusable);
    if ((exefs.empty() || romfs.empty()) && unusable) {  // packages: Pokémon Legends Z-A's (zaimport reads them)
        int compressed = 0;
        find_packages(src, 0, pkgs, compressed);
        if (pkgs.empty() && compressed) {
            set_failure(FAIL_UNUSABLE, TR("Your dump is compressed (.nsz / .xcz): decompress it to .nsp / .xci with "
                                          "NSZ first.", "O seu dump está comprimido (.nsz / .xcz): descomprima para .nsp / "
                                          ".xci com o NSZ antes."));
            goto done;
        }
        std::string bad, keys = find_keys(src, &bad), err;
        if (keys.empty()) {
            set_failure(FAIL_KEYS, bad.empty() ? "" : "\"" + bad + TR("\" isn't a prod.keys: it has no header_key line.",
                                                                       "\" não é um prod.keys: não tem a linha header_key."));
            goto done;
        }
        std::string title_keys = find_title_keys(src, keys);
        fprintf(stderr, "[launcher] %zu package(s), keys %s, title keys %s\n", pkgs.size(), keys.c_str(),
                title_keys.empty() ? "-" : title_keys.c_str());
        rt_remove_game_files(g_root.c_str());
        mkdir(g_root.c_str(), 0755);
        g_import_mode = true;
        set_job("Reading your game files...");
        if (!import_packages(pkgs, keys, title_keys, err)) {
            set_failure(err.find("base game") != std::string::npos || err.find("no game packages") != std::string::npos
                            ? FAIL_UNUSABLE : FAIL_IMPORT, err);
            goto done;
        }
        if (!build_id_ok(g_root + "/exefs/main")) { set_failure(FAIL_VERSION); goto done; }
        if (!build_game_code()) goto done;
        goto check;
    }
    if (exefs.empty() || romfs.empty()) { set_failure(unusable ? FAIL_UNUSABLE : FAIL_NOT_FOUND); goto done; }
    if (!build_id_ok(exefs + "/main")) { set_failure(FAIL_VERSION); goto done; }
    {
        // (the picked folder can't be LAS Recomp's own copy: setting up again deletes that first)
        char a[4096], b[4096];
        mkdir(g_root.c_str(), 0755);
        if (realpath(exefs.c_str(), a) && realpath(g_root.c_str(), b) && !strncmp(a, b, strlen(b)) &&
            (a[strlen(b)] == '/' || a[strlen(b)] == '\\' || !a[strlen(b)])) {
            set_failure(FAIL_NOT_FOUND);
            goto done;
        }
        rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
        mkdir(g_root.c_str(), 0755);
        unsigned long long rbytes = romfs_dir_bytes(romfs.c_str());
        g_total = rbytes;
        set_job("Copying the game files...");
        if (!romfs_copy_tree(exefs.c_str(), (g_root + "/exefs").c_str(), NULL) ||
            !romfs_copy_tree(romfs.c_str(), (g_root + "/romfs").c_str(), setup_progress)) {
            set_failure(FAIL_COPY);
            goto done;
        }
        g_phase_base = rbytes, g_done = rbytes;
        // (no data image: runtime/services/fs.c serves the copied romfs/ folder itself.) Retrying a cancelled
        // compilation then uses the copied files and their build cache.
        pthread_mutex_lock(&g_lock);
        g_src.clear();
        pthread_mutex_unlock(&g_lock);
        if (!build_game_code()) goto done;
    }
check:
    {
        std::string why = check_game_files(g_root);
        if (why.empty() && prompts_wanted()) {
            set_job("Drawing the button icons for your controller...");
            make_prompts(true);
        }
        if (why.empty()) set_job("Game files ready.");
        else set_failure(why.find("version") != std::string::npos ? FAIL_VERSION : FAIL_MISSING);
    }
done:
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_src = files[0];
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ a save from the player's Switch (or another copy)
// The game's save is its own files, as JKSV backs them up on a modded Switch (SD card: JKSV/<game>/<user - date>/,
// holding "main") and as save/save_0/ holds them here (runtime/services/fs.c): copied over as they are. The picked
// folder may be that backup, or one above it (the game's JKSV folder: its newest backup). The current save is moved
// to save/backup-<date>/ first.
static std::string g_save_pick, g_save_msg;
static bool g_save_failed;

static void SDLCALL picked_save(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_save_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}

// the folder holding "main" (the newest one, a few levels down)
static void find_save(const std::string &dir, int depth, std::string &best, time_t &best_t) {
    struct stat st;
    if (stat((dir + "/main").c_str(), &st) == 0 && S_ISREG(st.st_mode) && (best.empty() || st.st_mtime > best_t))
        best = dir, best_t = st.st_mtime;
    if (depth >= 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] != '.' && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    for (auto &s : sub) find_save(s, depth + 1, best, best_t);
}

// An archive's links and special files, removed right after it is opened (save/.import, mods/.install): tar refuses
// to write through a link by default, but a link left in the tree - "romfs -> /home/<you>", "a -> ..", a junction to
// C:\Users\<you> - would be followed afterwards by the copy below (another folder's files copied in, or no end to a
// loop) and by the game's own reads of a mod. Only plain files and folders are kept (plat_is_link: symlinks, devices
// and FIFOs on Linux / macOS; junctions and symlinks on Windows, whose tar makes them only with the rights to).
static void strip_links(const std::string &dir, int depth = 0) {
    if (depth > 32) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub, links;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string p = dir + "/" + n;
        if (plat_is_link(p.c_str())) links.push_back(p);
        else if (is_dir(p)) sub.push_back(p);
    }
    closedir(d);
    for (auto &p : links) {
        fprintf(stderr, "[launcher] %s: not a plain file or folder (a link), removed\n", rt_redact(p.c_str()));
        plat_remove_tree(p.c_str());  // (the link itself)
    }
    for (auto &s : sub) strip_links(s, depth + 1);
}

// plain copies (never links: the game writes its save in place, the backup it came from stays as it was)
static bool copy_save_tree(const std::string &src, const std::string &dst, int depth = 0) {
    if (depth > 32) return false;  // (a folder linked into itself: stop instead of copying forever)
    mkdir(dst.c_str(), 0755);
    DIR *d = opendir(src.c_str());
    if (!d) return false;
    bool ok = true;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string a = src + "/" + n, b = dst + "/" + n;
        if (plat_is_link(a.c_str())) continue;  // (a link inside the picked folder is skipped, not followed: strip_links)
        if (is_dir(a)) { ok &= copy_save_tree(a, b, depth + 1); continue; }
        FILE *in = fopen(a.c_str(), "rb"), *out = in ? fopen(b.c_str(), "wb") : NULL;
        if (in && out) {
            char buf[65536];
            size_t k;
            while ((k = fread(buf, 1, sizeof buf, in)) > 0) ok &= fwrite(buf, 1, k, out) == k;
        } else {
            ok = false;
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0) ok = false;
    }
    closedir(d);
    return ok;
}

static std::string system_tar(void);
static bool run_tool(const std::vector<const char *> &args, const char *log);
// Reuse the verified copy helper and Safety-backup naming from Save Restore.
// Import is a two-stage operation: selection only queues confirmation; no disk changes
// occur until the player explicitly confirms in the Saves tab.
static bool save_restore_stage_tree(const std::filesystem::path &src, const std::filesystem::path &dst);
static bool save_set_aside(std::string &backup);
extern "C" int g_start_screen;
static void import_save(const std::string &pick) {
    namespace fs = std::filesystem;
    g_save_failed = true;
    if (!g_start_screen || (getenv("LARECOMP_SAVE_DIR") && *getenv("LARECOMP_SAVE_DIR"))) {
        g_save_msg = TR("Import blocked: close gameplay and use the default save folder.",
                        "Importação bloqueada: feche o jogo e use a pasta padrão de saves.");
        return;
    }
    if (pick.empty()) return;
    fs::path root("save"), active = root / "save_0";
    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec) { g_save_msg = TR("Cannot create save directory; no changes made.",
                               "Não foi possível criar pasta de saves; nada foi alterado."); return; }
    bool hadActive = fs::exists(active, ec);
    if (ec || (hadActive && (fs::is_symlink(fs::symlink_status(active, ec)) ||
                             !fs::is_directory(active, ec) || ec))) {
        g_save_msg = TR("Import blocked: active save folder is not safe to replace.",
                        "Importação bloqueada: pasta do save atual inválida.");
        return;
    }
    // A fresh unique staging folder prevents two imports from sharing .import.
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));
    auto allocate = [&](const char *prefix) -> fs::path {
        for (int i = 1; i <= 100; ++i) {
            fs::path p = root / (std::string(prefix) + stamp + "-" + std::to_string(i));
            ec.clear();
            if (fs::create_directory(p, ec)) return p;
            if (ec) break;
        }
        return {};
    };
    fs::path extraction, stage;
    auto cleanup = [&]() {
        std::error_code ignored;
        if (!extraction.empty()) fs::remove_all(extraction, ignored);
        if (!stage.empty()) fs::remove_all(stage, ignored);
    };
    fs::path chosen(pick);
    fs::file_status status = fs::symlink_status(chosen, ec);
    if (ec || fs::is_symlink(status) ||
        (!fs::is_directory(status) && !fs::is_regular_file(status))) {
        g_save_msg = TR("Selected save source is unavailable or invalid; nothing changed.",
                        "Origem do save indisponível ou inválida; nada foi alterado.");
        return;
    }
    std::string source = pick;
    if (fs::is_regular_file(status)) {
        std::string ext = chosen.extension().string();
        for (char &c : ext) c = (char)tolower((unsigned char)c);
        if (ext != ".zip") {
            g_save_msg = TR("Choose a ZIP archive or a save folder (containing main).",
                            "Escolha arquivo ZIP ou pasta de save (contendo main).");
            return;
        }
        extraction = allocate(".import-unpack-");
        if (extraction.empty()) {
            g_save_msg = TR("Couldn't create ZIP staging folder; nothing changed.",
                            "Não foi possível preparar a pasta ZIP; nada mudou.");
            return;
        }
        std::string tar = system_tar();
        std::string log = std::string(rt_data_root()) + "/save/.import.log";
        std::string destination = extraction.string();
        if (!run_tool({tar.c_str(), "-x", "-f", pick.c_str(), "-C", destination.c_str()}, log.c_str())) {
            cleanup();
            g_save_msg = TR("ZIP extraction failed; current save was not touched.",
                            "Falha ao extrair ZIP; save atual não foi alterado.");
            return;
        }
        remove(log.c_str());
        strip_links(destination);
        source = extraction.string();
    }
    std::string from;
    time_t newest = 0;
    find_save(source, 0, from, newest);
    if (from.empty()) {
        cleanup();
        g_save_msg = TR("No main save found in the selected ZIP or folder; nothing changed.",
                        "Nenhum save main encontrado no ZIP ou pasta; nada foi alterado.");
        return;
    }
    stage = allocate(".import-stage-");
    if (stage.empty()) {
        cleanup();
        g_save_msg = TR("Could not create import staging folder; nothing changed.",
                        "Não foi possível preparar a importação; nada foi alterado.");
        return;
    }
    if (!save_restore_stage_tree(fs::path(from), stage)) {
        cleanup();
        g_save_msg = TR("Import copy verification failed; current save was not touched.",
                        "Verificação da cópia falhou; save atual não foi alterado.");
        return;
    }
    // All extraction and byte verification completes before the live save moves.
    std::string backup;
    if (hadActive && !save_set_aside(backup)) {
        cleanup();
        g_save_msg = TR("Could not protect current save; import cancelled without changes.",
                        "Não foi possível proteger o save atual; nada foi alterado.");
        return;
    }
    ec.clear();
    fs::rename(stage, active, ec);
    if (ec) {
        std::error_code rollback;
        if (!backup.empty()) fs::rename(backup, active, rollback);
        std::string reason = ec.message();
        cleanup();
        if (rollback) {
            g_save_msg = TR("CRITICAL: your original save is in Safety backups. Restore it before playing.",
                            "CRÍTICO: save original nos backups de segurança. Restaure antes de jogar.");
            fprintf(stderr, "[launcher] import activation FAILED: %s; rollback FAILED: %s; safety=%s\n",
                    reason.c_str(), rollback.message().c_str(), backup.c_str());
        } else {
            g_save_msg = TR("Import failed; original active save automatically recovered.",
                            "Falha na importação; save original recuperado.");
            fprintf(stderr, "[launcher] import activation FAILED: %s; original recovered\n", reason.c_str());
        }
        return;
    }
    cleanup();
    fprintf(stderr, "[launcher] save imported from %s; previous active Safety=%s\n",
            pick.c_str(), backup.empty() ? "(none)" : backup.c_str());
    g_save_failed = false;
    g_save_msg = backup.empty()
        ? TR("Save imported. There was no previous active save.", "Save importado. Não havia save ativo antes.")
        : TR("Save imported. Previous save preserved as a Safety backup.",
             "Save importado. Save anterior preservado como backup de segurança.");
}

// ------------------------------------------------------------------ the user's own Nintendo fonts (not shipped)
// runtime/hle/pl.c loads fonts/ first, else a close substitute (Hiragino Sans). Import copies recognized files only.
static const char *FONT_STD[] = {"nintendo_udsg-r_std_003.bfttf", "nintendo_udsg-r_std_003.ttf",
                                 "nintendo_udsgr_std_003.ttf", "nintendo_udsgr_std_003.bfttf"};
static const char *FONT_EXT[] = {"nintendo_ext_003.bfttf", "nintendo_ext_003.ttf"};
static std::vector<std::string> g_font_picks;
static std::string g_font_msg;

static bool have_font(const char *const *names, int n) {
    for (int i = 0; i < n; i++)
        if (file_exists(std::string("fonts/") + names[i])) return true;
    return false;
}

static void SDLCALL picked_fonts(void *, const char *const *files, int) {
    if (!files) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; files[i]; i++) g_font_picks.push_back(files[i]);
    pthread_mutex_unlock(&g_lock);
}

static void import_fonts() {
    pthread_mutex_lock(&g_lock);
    std::vector<std::string> picks;
    picks.swap(g_font_picks);
    pthread_mutex_unlock(&g_lock);
    if (picks.empty()) return;
    mkdir("fonts", 0755);
    int ok = 0, skipped = 0;
    for (auto &src : picks) {
        size_t slash = src.find_last_of("/\\");  // (Windows file dialogs give backslash paths: AUD01-009)
        std::string base = slash == std::string::npos ? src : src.substr(slash + 1), low = base;
        for (auto &c : low) c = (char)tolower(c);
        bool known = false;
        for (auto n : FONT_STD) known |= low == n;
        for (auto n : FONT_EXT) known |= low == n;
        if (!known) { skipped++; continue; }
        FILE *in = fopen(src.c_str(), "rb"), *out = fopen(("fonts/" + low).c_str(), "wb");
        if (in && out) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
            ok++;
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    g_font_msg = std::to_string(ok) + " font file(s) imported" + (skipped ? ", " + std::to_string(skipped) + " not recognized" : "") +
                 ". Used from the next game start.";
}

static void remove_fonts() {
    for (auto n : FONT_STD) unlink((std::string("fonts/") + n).c_str());
    for (auto n : FONT_EXT) unlink((std::string("fonts/") + n).c_str());
    g_font_msg = "Imported fonts removed: the substitute font is used.";
}

// ------------------------------------------------------------------ helpers for the Mods and Saves pages
// A system tool beside the OS: Windows 10+ ships bsdtar (libarchive: .zip, .rar, .7z) as System32\tar.exe; macOS's
// tar is bsdtar too; Linux: bsdtar when installed, else GNU tar (.tar archives only)
static std::string system_tar(void) {
#ifdef _WIN32
    const char *sr = getenv("SystemRoot");
    return std::string(sr ? sr : "C:\\Windows") + "\\System32\\tar.exe";
#else
    return file_exists("/usr/bin/bsdtar") ? "/usr/bin/bsdtar" : "/usr/bin/tar";
#endif
}
static bool run_tool(const std::vector<const char *> &args, const char *log) {
    std::vector<const char *> av = args;
    av.push_back(NULL);
    PlatProc p = plat_spawn(av.data(), log, false);
    return p && plat_proc_wait(p, true) == 0;
}
static std::string lower(std::string s) {
    for (auto &c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static std::string base_name(const std::string &p) {
    std::string s = p;
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    size_t k = s.find_last_of("/\\");
    return k == std::string::npos ? s : s.substr(k + 1);
}
static bool is_archive(const std::string &p) {
    std::string l = lower(p);
    for (const char *x : {".zip", ".rar", ".7z", ".tar", ".tar.gz", ".tgz"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return true;
    return false;
}
static std::string strip_archive_ext(std::string n) {
    std::string l = lower(n);
    for (const char *x : {".tar.gz", ".tgz", ".zip", ".rar", ".7z", ".tar"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return n.substr(0, n.size() - strlen(x));
    return n;
}
// a folder name that works on every OS: no separators or reserved characters, no trailing dots / spaces
static std::string safe_name(std::string n) {
    std::string o;
    for (char c : n) o += strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32 ? '_' : c;
    while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
    while (!o.empty() && (o[0] == '.' || o[0] == '_' || o[0] == ' ')) o.erase(0, 1);  // (fs.c: those are off)
    return o.empty() ? "mod" : o;
}
static int count_files(const std::string &dir, int depth = 0) {
    if (depth > 12) return 0;
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    int n = 0;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        n += is_dir(p) ? count_files(p, depth + 1) : 1;
    }
    closedir(d);
    return n;
}
// newest file time and total size under dir
static void tree_stat(const std::string &dir, time_t &newest, unsigned long long &bytes, int depth = 0) {
    DIR *d = depth < 8 ? opendir(dir.c_str()) : NULL;
    if (!d) return;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (stat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) tree_stat(p, newest, bytes, depth + 1);
        else bytes += (unsigned long long)st.st_size, newest = st.st_mtime > newest ? st.st_mtime : newest;
    }
    closedir(d);
}
static std::string fmt_time(time_t t) {
    char b[64];
    strftime(b, sizeof b, g_pt ? "%d/%m/%Y, %H:%M" : "%Y-%m-%d, %H:%M", localtime(&t));
    return b;
}
static std::string fmt_size(unsigned long long n) {
    char b[32];
    if (n >= (1ull << 30)) snprintf(b, sizeof b, "%.1f GB", n / 1073741824.0);
    else if (n >= (1ull << 20)) snprintf(b, sizeof b, "%.1f MB", n / 1048576.0);
    else snprintf(b, sizeof b, "%llu KB", (n + 1023) / 1024);
    std::string s = b;
    if (g_pt) for (auto &c : s) if (c == '.') c = ',';
    return s;
}

// ------------------------------------------------------------------ saves (save/save_0, its backups beside it)
struct SaveBackup { std::string dir; time_t when; bool automatic; };
static std::vector<SaveBackup> g_backups;
// Saves tab only: persistent selection across rescans, keyed by snapshot path.
// The live save/save_0 is never represented in this set.
static std::set<std::string> g_selected_backups;
static time_t g_save_time;
static unsigned long long g_save_bytes;
static bool g_save_scanned;
static std::string g_export_pick;

static void saves_scan(void) {
    g_save_time = 0, g_save_bytes = 0;
    // (the save the game plays: LARECOMP_SAVE_DIR as runtime/services/fs.c, else the data root's - as party_load)
    const char *sd = getenv("LARECOMP_SAVE_DIR");
    std::string s0 = sd && *sd ? std::string(sd) + "/save_0" : std::string("save/save_0");
    if (is_dir(s0.c_str())) tree_stat(s0.c_str(), g_save_time, g_save_bytes);
    g_backups.clear();
    if (DIR *d = opendir("save")) {
        while (struct dirent *e = readdir(d)) {
            int Y, M, D, h, m, sec;
            bool automatic = !strncmp(e->d_name, "auto-", 5);
            if (sscanf(e->d_name, automatic ? "auto-%4d%2d%2d-%2d%2d%2d" : "backup-%4d%2d%2d-%2d%2d%2d",
                       &Y, &M, &D, &h, &m, &sec) != 6) continue;
            if (!is_dir(std::string("save/") + e->d_name)) continue;
            struct tm tm = {};
            tm.tm_year = Y - 1900, tm.tm_mon = M - 1, tm.tm_mday = D, tm.tm_hour = h, tm.tm_min = m, tm.tm_sec = sec;
            tm.tm_isdst = -1;
            g_backups.push_back({std::string("save/") + e->d_name, mktime(&tm), automatic});
        }
        closedir(d);
    }
    std::sort(g_backups.begin(), g_backups.end(), [](const SaveBackup &a, const SaveBackup &b) { return a.when > b.when; });
    // Discard stale selections when folders were removed or backups rotated.
    std::set<std::string> present;
    for (const SaveBackup &b : g_backups) present.insert(b.dir);
    for (auto it = g_selected_backups.begin(); it != g_selected_backups.end();) {
        if (!present.count(*it)) it = g_selected_backups.erase(it);
        else ++it;
    }
    g_save_scanned = true;
}
// the current save moved aside as a dated backup ("" when there was none; false: it couldn't be)
static bool save_set_aside(std::string &backup) {
    backup.clear();
    if (!is_dir("save/save_0")) return true;
    char name[64];
    time_t now = time(NULL);
    strftime(name, sizeof name, "save/backup-%Y%m%d-%H%M%S", localtime(&now));
    backup = name;
    for (int i = 2; file_exists(backup); i++) backup = std::string(name) + "-" + std::to_string(i);
    return rename("save/save_0", backup.c_str()) == 0;
}
extern "C" int g_start_screen;  // Save restore must only operate on the launcher start screen.
// Confirm a copy has identical bytes before allowing it anywhere near save/save_0.
static bool save_restore_same_file(const std::filesystem::path &a, const std::filesystem::path &b) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto asz = fs::file_size(a, ec);
    if (ec) return false;
    auto bsz = fs::file_size(b, ec);
    if (ec || asz != bsz) return false;
    FILE *in = fopen(a.string().c_str(), "rb");
    FILE *out = fopen(b.string().c_str(), "rb");
    if (!in || !out) {
        if (in) fclose(in);
        if (out) fclose(out);
        return false;
    }
    bool same = true;
    unsigned char ib[65536], ob[65536];
    for (;;) {
        size_t n = fread(ib, 1, sizeof ib, in);
        size_t m = fread(ob, 1, sizeof ob, out);
        if (n != m || memcmp(ib, ob, n) != 0 || ferror(in) || ferror(out)) { same = false; break; }
        if (n == 0) break;
    }
    int closeIn = fclose(in), closeOut = fclose(out);
    if (closeIn != 0 || closeOut != 0) same = false;
    return same;
}
// No symlinks, devices or partial copies. Destination is an unused folder created by us.
static bool save_restore_stage_tree(const std::filesystem::path &src, const std::filesystem::path &dst) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::recursive_directory_iterator it(src, fs::directory_options::none, ec), end;
    if (ec) return false;
    for (; it != end; it.increment(ec)) {
        if (ec) return false;
        fs::path path = it->path();
        fs::file_status status = fs::symlink_status(path, ec);
        if (ec || fs::is_symlink(status)) return false;
        fs::path target = dst / path.lexically_relative(src);
        if (fs::is_directory(status)) {
            fs::create_directory(target, ec);
            if (ec) return false;
        } else if (fs::is_regular_file(status)) {
            if (!fs::copy_file(path, target, fs::copy_options::none, ec) || ec ||
                !save_restore_same_file(path, target)) return false;
        } else return false;
    }
    if (ec) return false;
    fs::path main = dst / "main";
    fs::file_status status = fs::symlink_status(main, ec);
    if (ec || !fs::is_regular_file(status)) return false;
    return fs::file_size(main, ec) > 0 && !ec;
}
static void save_restore(const std::string &dir) {
    namespace fs = std::filesystem;
    g_save_failed = true;
    // The game should not be writing saves while the launcher is showing.
    if (!g_start_screen || (getenv("LARECOMP_SAVE_DIR") && *getenv("LARECOMP_SAVE_DIR"))) {
        g_save_msg = TR("Restore blocked: close gameplay and use the default save folder.",
                        "Restauração bloqueada: feche o jogo e use a pasta de saves padrão.");
        return;
    }
    fs::path root("save"), source(dir), active = root / "save_0";
    bool listed = std::any_of(g_backups.begin(), g_backups.end(), [&](const SaveBackup &b) { return b.dir == dir; });
    std::error_code ec;
    fs::file_status sourceStatus = fs::symlink_status(source, ec);
    if (!listed || source.parent_path() != root || ec || !fs::is_directory(sourceStatus) ||
        fs::is_symlink(sourceStatus) || source == active) {
        g_save_msg = TR("Restore blocked: selected backup no longer exists or is invalid.",
                        "Restauração bloqueada: backup selecionado ausente ou inválido.");
        return;
    }
    fs::file_status mainStatus = fs::symlink_status(source / "main", ec);
    if (ec || !fs::is_regular_file(mainStatus) || fs::file_size(source / "main", ec) == 0 || ec) {
        g_save_msg = TR("Restore blocked: selected backup has no valid main save file.",
                        "Restauração bloqueada: backup sem arquivo main válido.");
        return;
    }
    bool hadActive = fs::exists(active, ec);
    if (ec || (hadActive && (fs::is_symlink(fs::symlink_status(active, ec)) ||
                             !fs::is_directory(active, ec) || ec))) {
        g_save_msg = TR("Restore blocked: active save folder is not safe to replace.",
                        "Restauração bloqueada: pasta do save atual inválida.");
        return;
    }
    // Staging lives beside the active folder so the final rename stays on one filesystem.
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));
    fs::path stage;
    for (int n = 1; n <= 100; ++n) {
        fs::path candidate = root / (std::string(".restore-stage-") + stamp + "-" + std::to_string(n));
        ec.clear();
        if (fs::create_directory(candidate, ec)) { stage = candidate; break; }
        if (ec) break;
    }
    if (stage.empty()) {
        g_save_msg = TR("Restore blocked: couldn't make a temporary staging folder.",
                        "Restauração bloqueada: não foi possível preparar pasta temporária.");
        return;
    }
    // A failed copy never touches the active save; clean only our temporary stage.
    if (!save_restore_stage_tree(source, stage)) {
        std::error_code cleanup;
        fs::remove_all(stage, cleanup);
        g_save_msg = TR("Restore failed during copy verification; current save was not touched.",
                        "Falha ao verificar cópia; save atual não foi alterado.");
        fprintf(stderr, "[launcher] restore stage verification FAILED: %s\n", dir.c_str());
        return;
    }
    std::string backup;
    if (hadActive && !save_set_aside(backup)) {
        std::error_code cleanup;
        fs::remove_all(stage, cleanup);
        g_save_msg = TR("Restore failed protecting current save; nothing changed.",
                        "Falha ao proteger o save atual; nada foi alterado.");
        return;
    }
    ec.clear();
    fs::rename(stage, active, ec);
    if (ec) {
        std::string failure = ec.message();
        std::error_code rollback;
        if (!backup.empty()) fs::rename(backup, active, rollback);
        std::error_code cleanup;
        fs::remove_all(stage, cleanup);
        if (rollback) {
            g_save_msg = TR("CRITICAL: original save is still in Safety backups. Restore manually before playing.",
                            "CRÍTICO: o save original está em backups de segurança. Recupere antes de jogar.");
            fprintf(stderr, "[launcher] restore activation FAILED: %s; rollback FAILED: %s; safety=%s\n",
                    failure.c_str(), rollback.message().c_str(), backup.c_str());
        } else {
            g_save_msg = TR("Restore failed, but your original active save was recovered automatically.",
                            "Falha ao restaurar, mas o save original foi recuperado automaticamente.");
            fprintf(stderr, "[launcher] restore activation FAILED: %s; original recovered\n", failure.c_str());
        }
        g_save_scanned = false;
        return;
    }
    fprintf(stderr, "[launcher] save restored from %s; previous active save Safety=%s\n",
            dir.c_str(), backup.empty() ? "(none)" : backup.c_str());
    g_save_failed = false;
    g_save_msg = backup.empty()
        ? TR("Backup restored. There was no previous active save.", "Backup restaurado. Não havia save ativo antes.")
        : TR("Backup restored. Previous save preserved as a Safety backup.",
             "Backup restaurado. Save anterior preservado como backup de segurança.");
    g_save_scanned = false;
}
// Only known, timestamped snapshot folders immediately inside save/ can be deleted.
// In particular, save/save_0 (the live save), save/ itself, and arbitrary paths
// are never accepted. Existing collision-suffixed safety backups are supported.
static bool backup_managed_name(const std::string &name) {
    bool automatic = name.compare(0, 5, "auto-") == 0;
    size_t prefix = automatic ? 5 : 7;
    if (!automatic && name.compare(0, 7, "backup-") != 0) return false;
    if (name.size() < prefix + 15) return false;
    for (size_t i = 0; i < 15; i++) {
        char ch = name[prefix + i];
        if (i == 8) { if (ch != '-') return false; }
        else if (ch < '0' || ch > '9') return false;
    }
    if (name.size() == prefix + 15) return true;
    // Older PKZA-created backups remain recognized for compatibility; no PKHeX editor ships.
    if (!automatic && name.compare(prefix+15,5,"-pkza")==0) {
        if(name.size()==prefix+20)return true;
        if(name.size()<=prefix+21 || name[prefix+20]!='-')return false;
        for(size_t i=prefix+21;i<name.size();i++)if(name[i]<'0'||name[i]>'9')return false;
        return true;
    }
    // save_set_aside() uses -2, -3, ... to resolve timestamp collisions.
    if (automatic || name[prefix + 15] != '-' || name.size() == prefix + 16) return false;
    for (size_t i = prefix + 16; i < name.size(); i++)
        if (name[i] < '0' || name[i] > '9') return false;
    return true;
}
static void save_delete_backup(const std::string &dir) {
    namespace fs = std::filesystem;
    fs::path path(dir);
    std::error_code ec;
    fs::file_status st = fs::symlink_status(path, ec);
    if (path.parent_path() != fs::path("save") || !backup_managed_name(path.filename().string()) ||
        ec || !fs::is_directory(st) || fs::is_symlink(st)) {
        g_save_failed = true;
        g_save_msg = TR("Refused to delete: not a managed backup folder.",
                        "Não foi possível apagar: pasta não é um backup gerenciado.");
        fprintf(stderr, "[launcher] backup delete refused: %s\n", dir.c_str());
        return;
    }
    // remove_all never follows symlinks inside the target; it removes the link itself.
    uintmax_t removed = fs::remove_all(path, ec);
    if (ec || removed == 0) {
        g_save_failed = true;
        g_save_msg = TR("Could not delete that backup. Check file permissions.",
                        "Não foi possível apagar o backup. Confira as permissões.");
        fprintf(stderr, "[launcher] backup delete FAILED: %s (%s)\n", dir.c_str(), ec.message().c_str());
    } else {
        g_save_failed = false;
        g_save_msg = TR("Selected backup deleted. Current save was not changed.",
                        "Backup selecionado apagado. O save atual não foi alterado.");
        fprintf(stderr, "[launcher] backup deleted: %s (%llu entries)\n", dir.c_str(),
                (unsigned long long)removed);
    }
    g_save_scanned = false;  // refresh the visible list on the next frame
}
// Every deletion still goes through save_delete_backup's managed-name and
// non-symlink checks. Failure of one selected folder doesn't skip the others.
static void save_delete_selected_backups(void) {
    const std::vector<std::string> batch(g_selected_backups.begin(), g_selected_backups.end());
    int deleted = 0, failed = 0;
    for (const auto& dir : batch) {
        save_delete_backup(dir);
        if (g_save_failed) ++failed;
        else ++deleted;
    }
    g_selected_backups.clear();
    g_save_scanned = false;
    g_save_failed = failed != 0;
    g_save_msg = std::to_string(deleted) + " selected backup(s) deleted; " +
                 std::to_string(failed) + " failed. Active save unchanged.";
    fprintf(stderr, "[launcher] multi-delete backups: %d deleted, %d failed\n", deleted, failed);
}
static void SDLCALL picked_export(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_export_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}
static void save_export(void) {
    pthread_mutex_lock(&g_lock);
    std::string out;
    out.swap(g_export_pick);
    pthread_mutex_unlock(&g_lock);
    if (out.empty()) return;
    if (lower(out).size() < 4 || lower(out).compare(lower(out).size() - 4, 4, ".zip")) out += ".zip";
    std::string tar = system_tar(), log = std::string(rt_data_root()) + "/save/.export.log";
    remove(out.c_str());
    // -a: the archive type from the name (.zip)
    bool ok = run_tool({tar.c_str(), "-a", "-c", "-f", out.c_str(), "-C", "save", "save_0"}, log.c_str());
    if (ok) remove(log.c_str());
    g_save_failed = !ok;
    g_save_msg = ok ? std::string(TR("Save exported to ", "Save exportado para ")) + out
                    : TR("The save couldn't be exported (save/.export.log says why).",
                         "Não deu para exportar o save (o motivo está em save/.export.log).");
    fprintf(stderr, "[launcher] save export to %s: %s\n", out.c_str(), ok ? "ok" : "failed");
}

// ------------------------------------------------------------------ screen
// MP4ReCOMP UIX 2.0 launcher (Design Kit v2.0 + Science Gothic / Exo 2):
//   - Header (79 px at 760p -> ~74 units at 720p): helmet emblem, italic bold MP4ReCOMP wordmark, PLAY / SAVES /
//     SETTINGS / ABOUT tabs, EXPERIMENTAL badge.
//   - Play page: Samus right-aligned hero art with matte left fade, hero typography, Game Installation card.
//   - Morph Ball view: active preparation over violet space art with rotating orb, vector orbit/scan rings, truthful
//     stage progress (indeterminate when no denominator), completion pulse.
//   - Secondary pages (Saves, Settings 5-group sidebar, About, Diagnostics): violet space backdrop + matte panels.
// Layout in 1280 x 720 units scaled to the window's height.
static ImFont *g_font_title, *g_font_menu, *g_font_small;  // Settings / menu sections + popup modals
static ImFont *F_BODY, *F_SMALL, *F_LABEL, *F_NAV, *F_H2, *F_H1, *F_BTN;  // UIX 2.0 font stack
static float g_fb = 1;  // pixel size per unit of a font's nominal size (1.0 for Science Gothic / Exo 2 / Segoe UI)
static float g_s = 1;   // window pixels per layout unit
static ImVec2 g_o;      // the window's top left
static float W_ = 1280, H_ = 720;  // the window in layout units
extern "C" int g_start_screen;  // runtime/hle/warp.c: the start screen is up (no game loaded: don't read its memory)
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
void menu_draw_single_section(int section, float scale, ImFont *font, ImFont *font_big, bool focus_first);  // menu.mm
void menu_tabs_focus(bool first_tab);
extern int g_tab_request_ext;
extern "C" void menu_apply_window_requests(void *sdl_window);
extern "C" void menu_render_shader_prep_preview(void *cmd, int tw, int th);
extern "C" void menu_notice(const char *text, int seconds);
extern "C" bool menu_notice_peek(char *out, size_t cap);
// The Randomizer tab's Play / Play Now on the start screen (rando_tab.mm, Link's Awakening): start with that seed
static bool g_play_pending;
extern "C" void launcher_play_seed(const char *seed) {
    snprintf(g_settings.rando_seed, sizeof g_settings.rando_seed, "%s", seed ? seed : "");
    g_play_pending = true;
}

// UIX 2.0 Design Kit tokens (specs/design-tokens.json + prototype v0.3)
static const ImU32 C_TEXT = IM_COL32(246, 243, 251, 255),      // #f6f3fb
                   C_SOFT = IM_COL32(188, 181, 200, 255),      // #bcb5c8
                   C_MUTED = IM_COL32(168, 156, 183, 255),     // #a89cb7
                   C_GOLD = IM_COL32(225, 69, 101, 255),       // #e14565 crimson wordmark
                   C_GOLD_HI = IM_COL32(212, 155, 248, 255),   // #d49bf8 lavender kicker
                   C_TEAL = IM_COL32(187, 100, 255, 255),      // #bb64ff violet accent
                   C_FOCUS = IM_COL32(212, 147, 255, 255),     // #d493ff focus ring
                   C_GREEN = IM_COL32(101, 216, 171, 255),     // #65d8ab ready mint
                   C_RED = IM_COL32(240, 107, 122, 255),
                   C_INK = IM_COL32(255, 255, 255, 255),
                   C_PANEL = IM_COL32(33, 23, 40, 232),        // #211728e8 panel top
                   C_PANEL_LO = IM_COL32(13, 11, 22, 237),     // #0d0b16ed panel bottom
                   C_LINE = IM_COL32(101, 65, 121, 128),       // #65417980 panel border
                   C_GLASS = IM_COL32(32, 23, 41, 255),        // #201729 secondary btn
                   C_GLASS_HOV = IM_COL32(56, 32, 72, 255),    // #382048 secondary hover
                   C_CANVAS = IM_COL32(10, 8, 18, 255),        // #0a0812 matte
                   C_SPACE_BASE = IM_COL32(11, 8, 19, 255),    // #0b0813 space base
                   C_PRIMARY_TOP = IM_COL32(228, 81, 109, 255),// #e4516d
                   C_PRIMARY_MID = IM_COL32(169, 31, 59, 255), // #a91f3b
                   C_PRIMARY_BOT = IM_COL32(128, 20, 45, 255), // #80142d
                   C_CRIMSON_RAIL = IM_COL32(193, 70, 112, 255),// #c14670 game-panel left accent
                   C_HEADER_L = IM_COL32(27, 16, 25, 255),     // #1b1019
                   C_HEADER_R = IM_COL32(13, 11, 19, 255),     // #0d0b13
                   C_HEADER_LINE = IM_COL32(74, 39, 77, 255),  // #4a274d
                   C_FOOTER = IM_COL32(16, 12, 23, 255),       // #100c17
                   C_FOOTER_LINE = IM_COL32(63, 41, 75, 255),  // #3f294b
                   C_CONTROL_LINE = IM_COL32(103, 71, 119, 255),// #674777
                   C_PROG_START = IM_COL32(129, 52, 188, 255), // #8134bc
                   C_PROG_END = IM_COL32(225, 139, 255, 255);  // #e18bff

static ImVec2 P(float x, float y) { return ImVec2(g_o.x + x * g_s, g_o.y + y * g_s); }
// the last item is hovered, or has the keyboard / controller cursor while that cursor shows (not the focus a mouse
// user never sees)
static bool item_hot(void) { return ImGui::IsItemHovered() || (ImGui::IsItemFocused() && GImGui->NavCursorVisible); }
static bool item_nav_focused(void) { return ImGui::IsItemFocused() && GImGui->NavCursorVisible; }
static ImVec2 S(float w, float h) { return ImVec2(w * g_s, h * g_s); }
// text of `size` units (the design's px at 720p); wrap: units, 0 = one line. Returns its size in units.
static ImVec2 text_size(ImFont *f, float size, const char *t, float wrap = 0) {
    ImVec2 v = f->CalcTextSizeA(size * g_fb * g_s, FLT_MAX, wrap * g_s, t);
    return ImVec2(v.x / g_s, v.y / g_s);
}
static ImVec2 text(ImDrawList *dl, ImFont *f, float size, float x, float y, ImU32 col, const char *t, float wrap = 0) {
    dl->AddText(f, size * g_fb * g_s, P(x, y), col, t, NULL, wrap * g_s);
    return text_size(f, size, t, wrap);
}
// Italicized text via subtle vertex shear (~9.5 deg) for the UIX 2.0 MP4ReCOMP wordmark
static ImVec2 text_italic(ImDrawList *dl, ImFont *f, float size, float x, float y, ImU32 col, const char *t) {
    int vstart = dl->VtxBuffer.Size;
    ImVec2 sz = text(dl, f, size, x, y, col, t);
    float base_y = P(x, y + sz.y).y;
    for (int i = vstart; i < dl->VtxBuffer.Size; ++i)
        dl->VtxBuffer[i].pos.x += (base_y - dl->VtxBuffer[i].pos.y) * 0.165f;
    return sz;
}
// letter-spaced text (tabs, kickers, eyebrows); track = extra units per letter
static ImVec2 tracked_size(ImFont *f, float size, const char *t, float track) {
    float w = 0, h = text_size(f, size, "A").y;
    for (const char *p = t; *p;) {
        unsigned c;
        int n = ImTextCharFromUtf8(&c, p, NULL);
        if (n <= 0) break;
        char one[8] = {0};
        memcpy(one, p, (size_t)n < sizeof one ? (size_t)n : sizeof one - 1);
        w += text_size(f, size, one).x + (p[n] ? track : 0);
        p += n;
    }
    return ImVec2(w, h);
}
static ImVec2 tracked(ImDrawList *dl, ImFont *f, float size, float x, float y, ImU32 col, const char *t, float track) {
    float cx = x;
    for (const char *p = t; *p;) {
        unsigned c;
        int n = ImTextCharFromUtf8(&c, p, NULL);
        if (n <= 0) break;
        char one[8] = {0};
        memcpy(one, p, (size_t)n < sizeof one ? (size_t)n : sizeof one - 1);
        cx += text(dl, f, size, cx, y, col, one).x + track;
        p += n;
    }
    return ImVec2(cx - x - track, text_size(f, size, "A").y);
}
// UIX 2.0 matte translucent panel: seamless 135-deg gradient (#211728e8 -> #0d0b16ed), 1px #65417980 border, 9px radius
static void panel_uix(ImDrawList *dl, float x, float y, float w, float h, bool accent_left = false, float r = 9.0f) {
    dl->AddRectFilled(P(x, y + 6), P(x + w, y + h + 8), IM_COL32(0, 0, 0, 68), (r + 2) * g_s);
    int vstart = dl->VtxBuffer.Size;
    dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 236), r * g_s);
    int vend = dl->VtxBuffer.Size;
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, vstart, vend, P(x, y), P(x + w, y + h), C_PANEL, C_PANEL_LO);
    dl->AddRect(P(x, y), P(x + w, y + h), C_LINE, r * g_s, 0, 1.0f * g_s);
    if (accent_left) {
        float ry = fminf(r * 0.8f, h * 0.25f);
        dl->AddRectFilled(P(x, y + ry), P(x + 2.5f, y + h - ry), C_CRIMSON_RAIL);
    }
}
static void panel(ImDrawList *dl, float x, float y, float w, float h, ImU32 fill = C_PANEL, ImU32 border = C_LINE,
                  float r = 9.0f) {
    (void)fill; (void)border;
    panel_uix(dl, x, y, w, h, false, r);
}

// line icons, drawn (crisp at any DPI): size = the box's side in units, centred on cx, cy
enum Icon { IC_NONE, IC_PLAY, IC_FOLDER, IC_UP_ARROW, IC_DOWN_ARROW, IC_CHECK, IC_X, IC_CHEV_UP, IC_CHEV_DOWN,
            IC_TRASH, IC_LAYERS, IC_SAVE, IC_RESTORE, IC_GLOBE, IC_CAMERA, IC_EXTERNAL };
static void icon(ImDrawList *dl, int k, float cx, float cy, float size, ImU32 col) {
    float u = size / 24, t = 2.0f * u * g_s;
    auto Q = [&](float x, float y) { return P(cx + (x - 12) * u, cy + (y - 12) * u); };
    auto L = [&](float x0, float y0, float x1, float y1) { dl->AddLine(Q(x0, y0), Q(x1, y1), col, t); };
    switch (k) {
    case IC_PLAY: dl->AddTriangleFilled(Q(7, 4), Q(20, 12), Q(7, 20), col); break;
    case IC_CAMERA: {
        ImVec2 body[]={Q(3,7),Q(8,7),Q(10,5),Q(15,5),Q(17,7),Q(21,7),Q(21,19),Q(3,19)};
        dl->AddPolyline(body,8,col,ImDrawFlags_Closed,t);
        dl->AddCircle(Q(12,13),4*u*g_s,col,20,t);
        break;
    }
    case IC_FOLDER: {
        ImVec2 p[] = {Q(3, 6), Q(9, 6), Q(11, 8), Q(21, 8), Q(21, 19), Q(3, 19)};
        dl->AddPolyline(p, 6, col, ImDrawFlags_Closed, t);
        break;
    }
    case IC_UP_ARROW: L(12, 16, 12, 4), L(7, 9, 12, 4), L(17, 9, 12, 4), L(4, 20, 20, 20); break;
    case IC_DOWN_ARROW: L(12, 4, 12, 16), L(7, 11, 12, 16), L(17, 11, 12, 16), L(4, 20, 20, 20); break;
    case IC_CHECK: L(5, 12, 10, 17), L(10, 17, 19, 7); break;
    case IC_X: L(6, 6, 18, 18), L(18, 6, 6, 18); break;
    case IC_CHEV_UP: L(6, 15, 12, 9), L(12, 9, 18, 15); break;
    case IC_CHEV_DOWN: L(6, 9, 12, 15), L(12, 15, 18, 9); break;
    case IC_TRASH: L(4, 7, 20, 7), L(9, 7, 9, 4), L(9, 4, 15, 4), L(15, 4, 15, 7), L(6, 7, 7, 20), L(7, 20, 17, 20),
                   L(17, 20, 18, 7); break;
    case IC_LAYERS: {
        ImVec2 a[] = {Q(12, 3), Q(21, 8), Q(12, 13), Q(3, 8)};
        dl->AddPolyline(a, 4, col, ImDrawFlags_Closed, t);
        L(3, 13, 12, 18), L(12, 18, 21, 13);
        break;
    }
    case IC_SAVE: {
        ImVec2 a[] = {Q(5, 3), Q(16, 3), Q(19, 6), Q(19, 21), Q(5, 21)};
        dl->AddPolyline(a, 5, col, ImDrawFlags_Closed, t);
        L(8, 3, 8, 9), L(8, 9, 16, 9), L(16, 9, 16, 3);
        break;
    }
    case IC_RESTORE:
        dl->PathArcTo(Q(12, 12), 8 * u * g_s, 3.14159f * 1.15f, 3.14159f * 2.95f, 20);
        dl->PathStroke(col, 0, t);
        L(4, 4, 4, 8), L(4, 8, 8, 8);
        break;
    case IC_GLOBE:
        dl->AddCircle(Q(12, 12), 9 * u * g_s, col, 24, t);
        dl->AddEllipse(Q(12, 12), ImVec2(4 * u * g_s, 9 * u * g_s), col, 0, 24, t);
        L(3, 12, 21, 12);
        break;
    case IC_EXTERNAL:
        L(7, 17, 17, 7);
        L(9, 7, 17, 7);
        L(17, 7, 17, 15);
        break;
    }
}
// Fallback geometric monogram if helmet emblem texture is absent
static void logo(ImDrawList *dl, float x, float y, float size) {
    float u = size / 30;
    auto Q = [&](float a, float b) { return P(x + a * u, y + b * u); };
    ImVec2 outer[] = {Q(15, 0), Q(30, 15), Q(15, 30), Q(0, 15)};
    dl->AddConvexPolyFilled(outer, 4, IM_COL32(70, 19, 38, 255));
    dl->AddPolyline(outer, 4, C_GOLD, ImDrawFlags_Closed, 1.6f * u * g_s);
    ImVec2 inner[] = {Q(15, 7), Q(23, 15), Q(15, 23), Q(7, 15)};
    dl->AddPolyline(inner, 4, IM_COL32(208, 159, 245, 200), ImDrawFlags_Closed, 1.2f * u * g_s);
    dl->AddCircleFilled(Q(15, 15), 3.6f * u * g_s, C_TEXT, 16);
    dl->AddCircle(Q(15, 15), 5.6f * u * g_s, IM_COL32(187, 100, 255, 140), 20, 1.0f * u * g_s);
}

// UIX 2.0 button (Design Kit v2.0 tokens: glossy crimson primary, dark violet secondary, subtle ghost, visible focus)
enum { BTN_PRIMARY, BTN_SECONDARY, BTN_GHOST, BTN_DANGER };
static bool button(const char *id, const char *label, float x, float y, float w, float h, int kind, bool enabled = true,
                   int ic = IC_NONE, ImFont *f = NULL, float fs = 14, bool default_focus = false) {
    if (!f) f = (kind == BTN_PRIMARY) ? F_BTN : F_LABEL;
    float isz = fs * 1.05f, pad = fmaxf(14.0f, h * 0.36f), tw = text_size(f, fs, label).x, gap = ic ? isz * 0.50f : 0;
    if (w <= 0) w = tw + 2 * pad + (ic ? isz + gap : 0);
    ImGui::SetCursorScreenPos(P(x, y));
    ImGui::BeginDisabled(!enabled);
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    if (default_focus) ImGui::SetItemDefaultFocus();
    bool hot = enabled && item_hot();
    bool nav_foc = enabled && item_nav_focused();
    ImGui::EndDisabled();
    if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = 5.0f;
    ImU32 fg = C_TEXT;
    if (!enabled && kind == BTN_GHOST) {
        fg = IM_COL32(168, 156, 183, 96);
    } else if (!enabled) {
        ImU32 dfill = (kind == BTN_PRIMARY) ? IM_COL32(140, 32, 54, 96) : IM_COL32(32, 23, 41, 115);
        ImU32 dbord = (kind == BTN_PRIMARY) ? IM_COL32(228, 81, 109, 64) : IM_COL32(103, 71, 119, 80);
        dl->AddRectFilled(P(x, y), P(x + w, y + h), dfill, r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), dbord, r * g_s, 0, 1.0f * g_s);
        fg = IM_COL32(246, 243, 251, 108);
    } else if (kind == BTN_PRIMARY) {
        // Seamless glossy crimson gradient (#e4516d -> #80142d) with subtle glow and top inner specular
        dl->AddRectFilled(P(x - 1, y + 3), P(x + w + 1, y + h + 5), IM_COL32(216, 39, 75, hot ? 76 : 44), (r + 2) * g_s);
        ImU32 c_top = hot ? IM_COL32(244, 102, 130, 255) : C_PRIMARY_TOP;
        ImU32 c_bot = hot ? IM_COL32(150, 26, 56, 255) : C_PRIMARY_BOT;
        int vstart = dl->VtxBuffer.Size;
        dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 255), r * g_s);
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, vstart, dl->VtxBuffer.Size, P(x, y), P(x, y + h), c_top, c_bot);
        dl->AddLine(P(x + r, y + 1.2f), P(x + w - r, y + 1.2f), IM_COL32(255, 198, 202, hot ? 105 : 72), 1.0f * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), hot ? IM_COL32(255, 152, 174, 200) : IM_COL32(244, 124, 147, 118), r * g_s, 0, 1.0f * g_s);
        fg = C_INK;
    } else if (kind == BTN_SECONDARY || kind == BTN_DANGER) {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), hot ? C_GLASS_HOV : C_GLASS, r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), kind == BTN_DANGER ? IM_COL32(240, 107, 122, hot ? 220 : 140)
                                              : hot ? IM_COL32(160, 104, 210, 220) : C_CONTROL_LINE, r * g_s, 0, 1.0f * g_s);
        fg = (kind == BTN_DANGER) ? C_RED : IM_COL32(227, 216, 236, 255);
    } else {
        if (hot) dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(187, 100, 255, 32), r * g_s);
        fg = hot ? C_TEXT : C_GOLD_HI;
    }
    if (nav_foc) {  // prototype v0.3 focus-visible ring (#d493ff, 2px, offset 3px)
        dl->AddRect(P(x - 3, y - 3), P(x + w + 3, y + h + 3), C_FOCUS, (r + 3) * g_s, 0, 2.0f * g_s);
    }
    float cx = x + (w - tw - (ic ? isz + gap : 0)) / 2, th = text_size(f, fs, label).y;
    if (ic == IC_EXTERNAL) {
        text(dl, f, fs, cx, y + (h - th) / 2, fg, label);
        icon(dl, ic, cx + tw + gap + isz / 2, y + h / 2, isz * 0.9f, fg);
    } else {
        if (ic) icon(dl, ic, cx + isz / 2, y + h / 2, isz, fg), cx += isz + gap;
        text(dl, f, fs, cx, y + (h - th) / 2, fg, label);
    }
    return pressed;
}
// an on / off switch (a button: A / click flips it)
static bool toggle(const char *id, bool *v, float x, float y, bool enabled = true) {
    float w = 44, h = 24;
    ImGui::SetCursorScreenPos(P(x, y));
    ImGui::BeginDisabled(!enabled);
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    bool hot = enabled && item_hot();
    bool nav_foc = enabled && item_nav_focused();
    ImGui::EndDisabled();
    if (pressed && enabled) *v = !*v;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 bg = !enabled ? IM_COL32(96, 72, 118, 72) : *v ? IM_COL32(179, 103, 242, 255) : IM_COL32(255, 255, 255, hot ? 76 : 46);
    dl->AddRectFilled(P(x, y), P(x + w, y + h), bg, h / 2 * g_s);
    float kx = *v ? x + w - h / 2 : x + h / 2;
    dl->AddCircleFilled(P(kx, y + h / 2), (h / 2 - 3) * g_s, !enabled ? IM_COL32(170, 158, 184, 128) : *v ? C_INK : C_SOFT);
    if (nav_foc) dl->AddRect(P(x - 3, y - 3), P(x + w + 3, y + h + 3), C_FOCUS, (h / 2 + 3) * g_s, 0, 2.0f * g_s);
    return pressed && enabled;
}

// ---- UIX 2.0 artwork textures (UI-04 fix: loaded per launcher session, released on vk_imgui_backend_shutdown)
struct LauncherTex {
    uint64_t id = 0;
    int w = 0, h = 0;
    std::string path;
};
static LauncherTex g_tex_hero, g_tex_space, g_tex_helmet, g_tex_morphball, g_tex_morphball_emi, g_tex_morphball_bloom;

static std::string launcher_art_find(const char *const *rels, int count, const char *env_override = NULL) {
    if (env_override) {
        if (const char *e = getenv(env_override))
            if (*e && file_exists(e)) return e;
    }
    for (int i = 0; i < count; ++i) {
        char res[1100];
        std::string dev_rel = std::string("launcher-art/") + rels[i];
        if (rt_resource(rels[i], dev_rel.c_str(), res, sizeof res)) return res;
        // (Run 206: a portable installation keeps the art in launcher-art/ next to the program, wherever it starts from)
        if (rt_resource(dev_rel.c_str(), NULL, res, sizeof res)) return res;
    }
    std::string up = "";
    for (int depth = 0; depth < 4; depth++, up += "../") {
        for (int i = 0; i < count; ++i) {
            std::string p = up + "launcher-art/" + rels[i];
            if (file_exists(p)) return p;
        }
    }
    return "";
}
static void launcher_tex_load(LauncherTex &dst, const char *label, const char *const *rels, int count, const char *env_override = NULL) {
    dst = {};
#ifndef __APPLE__
    std::string found = launcher_art_find(rels, count, env_override);
    if (found.empty()) {
        fprintf(stderr, "[launcher] %s art not found: using fallback\n", label);
        return;
    }
    int w = 0, h = 0, ch = 0;
    unsigned char *px = stbi_load(found.c_str(), &w, &h, &ch, 4);
    if (!px || w <= 0 || h <= 0 || w > 8192 || h > 8192) {
        fprintf(stderr, "[launcher] can't read %s art %s\n", label, found.c_str());
        if (px) stbi_image_free(px);
        return;
    }
    dst.id = vk_imgui_texture_rgba(px, w, h);
    stbi_image_free(px);
    if (dst.id) dst.w = w, dst.h = h, dst.path = found;
    fprintf(stderr, "[launcher] %s art %s (%dx%d)%s\n", label, rt_redact(found.c_str()), w, h, dst.id ? "" : ": upload failed");
#else
    (void)label; (void)rels; (void)count; (void)env_override;
#endif
}
// Shared helper for menu.mm (startup shader preparation screen) to load UIX 2.0 artwork into its ImGui context
uint64_t launcher_load_art_rgba(const char *const *rels, int count, int *out_w, int *out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
#ifndef __APPLE__
    std::string found = launcher_art_find(rels, count, NULL);
    if (found.empty()) return 0;
    int w = 0, h = 0, ch = 0;
    unsigned char *px = stbi_load(found.c_str(), &w, &h, &ch, 4);
    if (!px || w <= 0 || h <= 0 || w > 8192 || h > 8192) {
        if (px) stbi_image_free(px);
        return 0;
    }
    uint64_t id = vk_imgui_texture_rgba(px, w, h);
    stbi_image_free(px);
    if (id) {
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
    }
    return id;
#else
    (void)rels; (void)count;
    return 0;
#endif
}
// Shared helper for both launcher.mm and menu.mm: derives 3 pixel-locked textures from morphball-prototype-disc.png:
//   1) dimmed-seam base (metallic gold shell untouched, violet seam pulled down into deep unpowered indigo-violet)
//   2) crisp pixel-exact emissive violet/white seam mask (with neighborhood white-hot seam core rescue)
//   3) soft 2-pass blurred bloom of the seam (with circular edge fade so no square quad edge ever clips)
void launcher_load_morphball_set(uint64_t *out_base, uint64_t *out_emi, uint64_t *out_bloom, int *out_w, int *out_h) {
    if (out_base) *out_base = 0;
    if (out_emi) *out_emi = 0;
    if (out_bloom) *out_bloom = 0;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
#ifndef __APPLE__
    static const char *ball_names[] = {"animation/morphball-prototype-disc.png", "animation/morphball-prototype-crop.png"};
    std::string found = launcher_art_find(ball_names, 2, NULL);
    if (found.empty()) return;
    int w = 0, h = 0, ch = 0;
    unsigned char *px = stbi_load(found.c_str(), &w, &h, &ch, 4);
    if (!px || w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        if (px) stbi_image_free(px);
        return;
    }
    const size_t npix = (size_t)w * (size_t)h;
    std::vector<float> bg_map(npix, 0.0f);
    std::vector<float> em_w(npix, 0.0f);
    std::vector<unsigned char> base_px(npix * 4, 0);
    std::vector<unsigned char> emi_px(npix * 4, 0);

    // Pass 1: per-pixel violet/magenta chroma (excludes warm gold and neutral metallic highlights where B <= G)
    for (size_t i = 0; i < npix; ++i) {
        unsigned char a = px[i * 4 + 3];
        if (!a) continue;
        float r = (float)px[i * 4 + 0], g = (float)px[i * 4 + 1], b = (float)px[i * 4 + 2];
        float bg = b - g, rg = r - g;
        bg_map[i] = bg;
        float w1 = bg > 8.0f ? fminf(1.0f, (bg - 8.0f) / 50.0f) : 0.0f;
        float w2 = (b > 185.0f && r > 185.0f && bg > 2.0f && rg > 2.0f)
                 ? fminf(1.0f, (fminf(bg, rg) - 2.0f) / 14.0f) : 0.0f;
        em_w[i] = fmaxf(w1, w2);
    }

    // Pass 2: rescue pure white-hot pixels right down the center of the neon violet seam using local magenta surround;
    // metallic gold specular highlights sit in warm orange-gold surround (bg <= 0) and remain 100% untouched.
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t i = (size_t)y * (size_t)w + (size_t)x;
            unsigned char a = px[i * 4 + 3];
            if (!a) continue;
            float r = (float)px[i * 4 + 0], g = (float)px[i * 4 + 1], b = (float)px[i * 4 + 2];
            float m = em_w[i];
            if (r > 192.0f && g > 180.0f && b > 192.0f && m < 0.99f) {
                float max_nb = 0.0f;
                int y0 = y > 4 ? y - 4 : 0, y1 = y + 4 < h ? y + 4 : h - 1;
                int x0 = x > 4 ? x - 4 : 0, x1 = x + 4 < w ? x + 4 : w - 1;
                for (int ny = y0; ny <= y1; ++ny) {
                    const float *row = &bg_map[(size_t)ny * (size_t)w];
                    for (int nx = x0; nx <= x1; ++nx)
                        if (row[nx] > max_nb) max_nb = row[nx];
                }
                if (max_nb > 34.0f) {
                    float core = fminf(1.0f, (max_nb - 34.0f) / 28.0f);
                    if (core > m) m = core;
                }
            }
            float lum = (0.299f * r + 0.587f * g + 0.114f * b) / 255.0f;
            float bright = fminf(1.0f, fmaxf(0.0f, (lum - 0.14f) / 0.54f));
            float e = m * (0.22f + 0.78f * bright);

            auto clamp8 = [](float v) -> unsigned char {
                int iv = (int)(v + 0.5f);
                return (unsigned char)(iv < 0 ? 0 : iv > 255 ? 255 : iv);
            };
            // Dimmed-seam base: gold shell untouched (e=0), violet seam pulled down into unpowered deep indigo
            base_px[i * 4 + 0] = clamp8(r * (1.0f - 0.80f * e) + 16.0f * e);
            base_px[i * 4 + 1] = clamp8(g * (1.0f - 0.90f * e) + 5.0f * e);
            base_px[i * 4 + 2] = clamp8(b * (1.0f - 0.66f * e) + 36.0f * e);
            base_px[i * 4 + 3] = a;

            // Crisp pixel-exact emissive seam mask
            emi_px[i * 4 + 0] = px[i * 4 + 0];
            emi_px[i * 4 + 1] = px[i * 4 + 1];
            emi_px[i * 4 + 2] = px[i * 4 + 2];
            emi_px[i * 4 + 3] = clamp8((float)a * e);
        }
    }

    // Pass 3: 2-pass separable box blur (radius 5) of premultiplied emissive mask for soft rotating seam bloom
    std::vector<float> buf_a(npix * 4, 0.0f), buf_b(npix * 4, 0.0f);
    for (size_t i = 0; i < npix; ++i) {
        float af = (float)emi_px[i * 4 + 3] / 255.0f;
        buf_a[i * 4 + 0] = (float)emi_px[i * 4 + 0] * af;
        buf_a[i * 4 + 1] = (float)emi_px[i * 4 + 1] * af;
        buf_a[i * 4 + 2] = (float)emi_px[i * 4 + 2] * af;
        buf_a[i * 4 + 3] = af * 255.0f;
    }
    const int rad = 5;
    for (int pass = 0; pass < 2; ++pass) {
        // Horizontal
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
                int x0 = x - rad < 0 ? 0 : x - rad, x1 = x + rad >= w ? w - 1 : x + rad;
                float inv = 1.0f / (float)(x1 - x0 + 1);
                for (int nx = x0; nx <= x1; ++nx) {
                    size_t k = ((size_t)y * (size_t)w + (size_t)nx) * 4;
                    s0 += buf_a[k + 0]; s1 += buf_a[k + 1]; s2 += buf_a[k + 2]; s3 += buf_a[k + 3];
                }
                size_t d = ((size_t)y * (size_t)w + (size_t)x) * 4;
                buf_b[d + 0] = s0 * inv; buf_b[d + 1] = s1 * inv; buf_b[d + 2] = s2 * inv; buf_b[d + 3] = s3 * inv;
            }
        }
        // Vertical
        for (int y = 0; y < h; ++y) {
            int y0 = y - rad < 0 ? 0 : y - rad, y1 = y + rad >= h ? h - 1 : y + rad;
            float inv = 1.0f / (float)(y1 - y0 + 1);
            for (int x = 0; x < w; ++x) {
                float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
                for (int ny = y0; ny <= y1; ++ny) {
                    size_t k = ((size_t)ny * (size_t)w + (size_t)x) * 4;
                    s0 += buf_b[k + 0]; s1 += buf_b[k + 1]; s2 += buf_b[k + 2]; s3 += buf_b[k + 3];
                }
                size_t d = ((size_t)y * (size_t)w + (size_t)x) * 4;
                buf_a[d + 0] = s0 * inv; buf_a[d + 1] = s1 * inv; buf_a[d + 2] = s2 * inv; buf_a[d + 3] = s3 * inv;
            }
        }
    }
    std::vector<unsigned char> bloom_px(npix * 4, 0);
    const float hcx = (float)w * 0.5f, hcy = (float)h * 0.5f, max_r = fminf(hcx, hcy);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t i = (size_t)y * (size_t)w + (size_t)x;
            float dx = ((float)x + 0.5f - hcx) / max_r, dy = ((float)y + 0.5f - hcy) / max_r;
            float dist = sqrtf(dx * dx + dy * dy);
            float edge_fade = dist < 0.94f ? 1.0f : fmaxf(0.0f, 1.0f - (dist - 0.94f) / 0.06f);
            float a = buf_a[i * 4 + 3] * edge_fade;
            if (a < 0.5f) continue;
            float inv_a = 255.0f / fmaxf(1.0f, buf_a[i * 4 + 3]);
            auto clamp8 = [](float v) -> unsigned char {
                int iv = (int)(v + 0.5f);
                return (unsigned char)(iv < 0 ? 0 : iv > 255 ? 255 : iv);
            };
            bloom_px[i * 4 + 0] = clamp8(buf_a[i * 4 + 0] * inv_a);
            bloom_px[i * 4 + 1] = clamp8(buf_a[i * 4 + 1] * inv_a);
            bloom_px[i * 4 + 2] = clamp8(buf_a[i * 4 + 2] * inv_a);
            bloom_px[i * 4 + 3] = clamp8(fminf(255.0f, a * 1.15f));
        }
    }

    uint64_t id_base = vk_imgui_texture_rgba(base_px.data(), w, h);
    uint64_t id_emi = vk_imgui_texture_rgba(emi_px.data(), w, h);
    uint64_t id_bloom = vk_imgui_texture_rgba(bloom_px.data(), w, h);
    stbi_image_free(px);
    if (out_base) *out_base = id_base;
    if (out_emi) *out_emi = id_emi;
    if (out_bloom) *out_bloom = id_bloom;
    if (id_base) {
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
    }
    fprintf(stderr, "[launcher] morphball emissive set %s (%dx%d): base=%s emi=%s bloom=%s\n",
            rt_redact(found.c_str()), w, h, id_base ? "ok" : "fail", id_emi ? "ok" : "fail", id_bloom ? "ok" : "fail");
#else
    (void)out_base; (void)out_emi; (void)out_bloom; (void)out_w; (void)out_h;
#endif
}
static void launcher_art_load(void) {
    static const char *hero_names[] = {"hero.jpg", "hero.png", "hero.jpeg"};
    static const char *space_names[] = {"space.jpg", "space.png"};
    static const char *helmet_names[] = {"icons/helmet-transparent.png", "icons/helmet-256.png", "icons/helmet-128.png"};
    launcher_tex_load(g_tex_hero, "hero", hero_names, 3, "MP4_LAUNCHER_ART");
    launcher_tex_load(g_tex_space, "space", space_names, 2);
    launcher_tex_load(g_tex_helmet, "helmet", helmet_names, 3);
    g_tex_morphball = {}; g_tex_morphball_emi = {}; g_tex_morphball_bloom = {};
    int bw = 0, bh = 0;
    launcher_load_morphball_set(&g_tex_morphball.id, &g_tex_morphball_emi.id, &g_tex_morphball_bloom.id, &bw, &bh);
    g_tex_morphball.w = g_tex_morphball_emi.w = g_tex_morphball_bloom.w = bw;
    g_tex_morphball.h = g_tex_morphball_emi.h = g_tex_morphball_bloom.h = bh;
}
static void launcher_art_reset(void) {
    // Vulkan images, views, and descriptors owned by this ImGui context are freed by vk_imgui_backend_shutdown().
    g_tex_hero = {};
    g_tex_space = {};
    g_tex_helmet = {};
    g_tex_morphball = {};
    g_tex_morphball_emi = {};
    g_tex_morphball_bloom = {};
}

// glow: concentric soft discs (ImGui has no radial gradient)
static void glow(ImDrawList *dl, ImVec2 c, float radius, int r, int g, int b, int alpha) {
    for (int i = 10; i >= 1; i--)
        dl->AddCircleFilled(c, radius * i / 10.0f, IM_COL32(r, g, b, alpha / 10), 64);
}
static void draw_image_cover(ImDrawList *dl, const LauncherTex &tex, ImVec2 mn, ImVec2 mx, float align_x, float align_y,
                             float zoom = 1.0f, ImU32 tint = IM_COL32(255, 255, 255, 255)) {
    float bw = mx.x - mn.x, bh = mx.y - mn.y;
    if (!tex.id || tex.w <= 0 || tex.h <= 0 || bw <= 1 || bh <= 1) return;
    float pr = (float)tex.w / (float)tex.h, br = bw / bh;
    float u_span = 1.0f / zoom, v_span = 1.0f / zoom;
    if (pr > br) u_span *= (br / pr);
    else v_span *= (pr / br);
    float u0 = (1.0f - u_span) * align_x;
    float v0 = (1.0f - v_span) * align_y;
    dl->AddImage((ImTextureID)tex.id, mn, mx, ImVec2(u0, v0), ImVec2(u0 + u_span, v0 + v_span), tint);
}
static void draw_hero_bg(ImDrawList *dl, ImVec2 o, ImVec2 ds, float header_h, float footer_h) {
    dl->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), C_CANVAS);
    float k = ds.y / 720.0f;
    float top = o.y + header_h * k, bot = o.y + ds.y - footer_h * k, ah = bot - top;
    if (ah <= 10.0f) return;
    glow(dl, ImVec2(o.x + ds.x * 0.08f, bot), 420 * k, 128, 20, 45, 55);
    glow(dl, ImVec2(o.x + ds.x * 0.76f, top + ah * 0.45f), 460 * k, 120, 56, 198, 68);
    if (g_tex_hero.id) {
        // Right-aligned Samus hero (v0.3: background right center / auto 115%), preserving aspect ratio
        float draw_h = ah * 1.15f;
        float draw_w = draw_h * ((float)g_tex_hero.w / (float)g_tex_hero.h);
        float rx = o.x + ds.x;
        float lx = rx - draw_w;
        float cy = top + ah * 0.5f;
        dl->PushClipRect(ImVec2(o.x, top), ImVec2(rx, bot), true);
        dl->AddImage((ImTextureID)g_tex_hero.id, ImVec2(lx, cy - draw_h * 0.5f), ImVec2(rx, cy + draw_h * 0.5f));
        dl->PopClipRect();
        // Multi-stop horizontal left fade matching prototype v0.3: solid matte 0-22%, soft ramp 22-35-58-80%
        float x0 = o.x, x22 = o.x + ds.x * 0.22f, x36 = o.x + ds.x * 0.36f, x58 = o.x + ds.x * 0.58f, x80 = o.x + ds.x * 0.80f;
        dl->AddRectFilled(ImVec2(x0, top), ImVec2(x22, bot), IM_COL32(10, 8, 18, 250));
        dl->AddRectFilledMultiColor(ImVec2(x22, top), ImVec2(x36, bot),
                                    IM_COL32(10, 8, 18, 245), IM_COL32(10, 8, 18, 200),
                                    IM_COL32(10, 8, 18, 200), IM_COL32(10, 8, 18, 245));
        dl->AddRectFilledMultiColor(ImVec2(x36, top), ImVec2(x58, bot),
                                    IM_COL32(10, 8, 18, 200), IM_COL32(10, 8, 18, 54),
                                    IM_COL32(10, 8, 18, 54), IM_COL32(10, 8, 18, 200));
        dl->AddRectFilledMultiColor(ImVec2(x58, top), ImVec2(x80, bot),
                                    IM_COL32(10, 8, 18, 54), IM_COL32(10, 8, 18, 0),
                                    IM_COL32(10, 8, 18, 0), IM_COL32(10, 8, 18, 54));
        // Subtle bottom vignette into footer
        dl->AddRectFilledMultiColor(ImVec2(x0, bot - ah * 0.25f), ImVec2(rx, bot),
                                    IM_COL32(9, 7, 17, 0), IM_COL32(9, 7, 17, 0),
                                    IM_COL32(9, 7, 17, 175), IM_COL32(9, 7, 17, 175));
    }
}
static void draw_space_bg(ImDrawList *dl, ImVec2 o, ImVec2 ds, float header_h, float footer_h) {
    dl->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), C_SPACE_BASE);
    float k = ds.y / 720.0f;
    float top = o.y + header_h * k, bot = o.y + ds.y - footer_h * k;
    if (g_tex_space.id) {
        draw_image_cover(dl, g_tex_space, ImVec2(o.x, top), ImVec2(o.x + ds.x, bot), 0.5f, 0.5f);
        // Subtle dark veil matching prototype v0.3 (#09061254 -> #09061280) for crisp legibility
        dl->AddRectFilledMultiColor(ImVec2(o.x, top), ImVec2(o.x + ds.x, bot),
                                    IM_COL32(9, 6, 18, 86), IM_COL32(9, 6, 18, 86),
                                    IM_COL32(9, 6, 18, 132), IM_COL32(9, 6, 18, 132));
    } else {
        glow(dl, ImVec2(o.x + ds.x * 0.25f, top + (bot - top) * 0.5f), 480 * k, 118, 36, 180, 72);
        glow(dl, ImVec2(o.x + ds.x * 0.78f, top + (bot - top) * 0.3f), 400 * k, 96, 26, 150, 56);
    }
}

// Reduced motion detection (MP4_REDUCED_MOTION=1 or Windows user animation preference)
bool launcher_reduced_motion(void) {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    if (const char *e = getenv("MP4_REDUCED_MOTION")) {
        cached = (e[0] == '1' || e[0] == 'y' || e[0] == 'Y') ? 1 : 0;
        return cached != 0;
    }
#ifdef _WIN32
    BOOL anim = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0)) {
        cached = anim ? 0 : 1;
        return cached != 0;
    }
#endif
    cached = 0;
    return false;
}

// ---- first PLAY ever & launcher confirmation popups (UIX 2.0 unified typography & palette)
static bool g_tip_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:tip / :aspect)
static bool begin_question(const char *id, float s) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 680 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32 * s, 26 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(5.f/255.f, 3.f/255.f, 9.f/255.f, 0.74f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(20.f/255.f, 14.f/255.f, 30.f/255.f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(152.f/255.f, 92.f/255.f, 210.f/255.f, 0.72f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(168.f/255.f, 156.f/255.f, 183.f/255.f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(32.f/255.f, 23.f/255.f, 41.f/255.f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(56.f/255.f, 32.f/255.f, 72.f/255.f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(169.f/255.f, 31.f/255.f, 59.f/255.f, 1.0f));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    if (open) {
        ImGui::PushFont(g_font_small);
        ImGui::SetWindowFontScale(1.1f);
    } else {
        ImGui::PopStyleColor(8);
        ImGui::PopStyleVar(4);
    }
    return open;
}
static void end_question(void) {
    ImGui::PopFont();
    ImGui::EndPopup();
    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(4);
}
static bool popup_primary_button(const char *label, ImVec2 sz) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(169.f/255.f, 31.f/255.f, 59.f/255.f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(212.f/255.f, 54.f/255.f, 88.f/255.f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(128.f/255.f, 20.f/255.f, 45.f/255.f, 1.0f));
    bool r = ImGui::Button(label, sz);
    ImGui::PopStyleColor(3);
    return r;
}
static void popup_heading(const char *title) {
    ImGui::PushFont(g_font_menu);
    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.0f), "%s", title);
    ImGui::PopFont();
    ImGui::Spacing();
}
static bool aspect_prompt(float s) {
    bool done = false;
    if (begin_question("##aspect", s)) {
        ImGui::PushTextWrapPos(0);
        popup_heading("How would you like to play?");
        ImGui::TextDisabled("You can change this any time in Settings > Video.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 16 * s));
        float bw = 270 * s, gap = 16 * s;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 2 * bw - gap) * 0.5f);
        int pick = -1;
        ImGui::SetItemDefaultFocus();
        if (popup_primary_button("Authentic 16:9", ImVec2(bw, 42 * s))) pick = ASPECT_ORIGINAL;
        ImGui::SameLine(0, gap);
        if (ImGui::Button("Unlocked (fill screen)", ImVec2(bw, 42 * s))) pick = ASPECT_UNLOCKED;
        if (pick >= 0) {
            g_settings.aspect = pick;
            g_settings.aspect_asked = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        end_question();
    }
    return done;
}
static bool menu_tip(float s) {
    bool go = false;
    if (begin_question("##menutip", s)) {
        ImGui::PushTextWrapPos(520 * s);
        popup_heading("In-Game Settings & Controls");
        ImGui::TextWrapped("Open settings in game with F1 on keyboard, or on a controller with the Guide / Home "
                           "button (or Back + Start / View + Menu together).");
        ImGui::Dummy(ImVec2(0, 8 * s));
        ImGui::TextDisabled("Controller mode is active by default so your desktop cursor stays free. You can switch "
                            "to Keyboard & Mouse anytime in Settings > Controls.");
        ImGui::Dummy(ImVec2(0, 10 * s));
        ImGui::TextWrapped("The first time you enter an area or see a cutscene, you may notice brief black flashes, "
                           "missing objects or stutters while shaders compile. These usually decrease on repeat "
                           "visits. If flashes keep happening in the same scene, use Diagnostics to export a report "
                           "for review.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 16 * s));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 180 * s) * 0.5f);
        ImGui::SetItemDefaultFocus();
        if (popup_primary_button("OK", ImVec2(180 * s, 42 * s)) || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
            g_settings.menu_tip_seen = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        end_question();
    }
    return go;
}

// Controllers, as in the in-game menu (runtime/ui/menu.mm): read straight from SDL, confirm / back as the Controls
// tab's Confirm button says (pad_nav.h: the game's layout, or the controller's convention); d-pad / left stick move;
// L / R change pages. (ImGui's own SDL gamepad handling is switched off.)
// AUD01-025: the controllers the start screen opened: each once (a start screen after Quit to Start Screen no longer
// opens them again), closed when unplugged. They stay open while the game runs: the in-game menu takes every
// controller's events through them (runtime/ui/menu.mm), the game reads its own (runtime/hle/input.c; SDL counts opens)
static SDL_Gamepad *g_launcher_pads[16];
static bool g_lpad_held[4];  // the left stick as the d-pad: left, right, up, down held
static void launcher_pad_open(SDL_JoystickID id) {
    for (SDL_Gamepad *p : g_launcher_pads) if (p && SDL_GetGamepadID(p) == id) return;
    for (SDL_Gamepad *&p : g_launcher_pads)
        if (!p) { p = SDL_OpenGamepad(id); return; }
}
static void launcher_pad_release_stick(void) {  // (held d-pad directions let go: no endless scrolling)
    const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                              ImGuiKey_GamepadDpadDown};
    for (int i = 0; i < 4; i++)
        if (g_lpad_held[i]) g_lpad_held[i] = false, ImGui::GetIO().AddKeyEvent(keys[i], false);
}
static void launcher_pad_open_all(void) {
    for (SDL_Gamepad *&p : g_launcher_pads)  // (unplugged while the game ran: its removal went to the game's loop)
        if (p && !SDL_GamepadConnected(p)) SDL_CloseGamepad(p), p = NULL;
    for (bool &h : g_lpad_held) h = false;
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) launcher_pad_open(ids[i]);
    SDL_free(ids);
}
// true when the event was a controller event (handled here)
static bool launcher_pad_event(const SDL_Event &e) {
    ImGuiIO &io = ImGui::GetIO();
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        launcher_pad_open(e.gdevice.which);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        return true;
    case SDL_EVENT_GAMEPAD_REMOVED:
        for (SDL_Gamepad *&p : g_launcher_pads)
            if (p && SDL_GetGamepadID(p) == e.gdevice.which) SDL_CloseGamepad(p), p = NULL;
        launcher_pad_release_stick();
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        ImGuiKey k = ui_pad_key(e.gbutton.which, e.gbutton.button, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only): pressed past half
        // way, released under 0.3
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            bool *held = g_lpad_held;  // left, right, up, down
            bool x = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX;
            int neg = x ? 0 : 2, pos = neg + 1;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            for (int i : {neg, pos}) {
                float m = i == neg ? -v : v;
                bool now = held[i] ? m > 0.3f : m > 0.5f;
                if (now != held[i]) { held[i] = now; io.AddKeyEvent(keys[i], now); }
            }
        }
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, v > 0.3f, v > 0.3f ? v : 0);
        } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, v > 0.3f, v > 0.3f ? v : 0);
        }
        return true;
    }
    default: return false;
    }
}

// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory)
static void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    {   // MP4-UI-02: a folder that isn't there yet (logs\ before the first logged session) is made, not silently skipped
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(path), ec);
    }
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

// UIX 2.0: Locate real logs/play.log in Windows Explorer (resolved against actual data root).
// Returns true if found and opened; false if missing (caller shows informative fallback popup).
static std::string g_locate_log_msg;
static bool g_locate_log_has_dir = false;
static bool g_locate_log_has_host = false;
static bool select_file_in_explorer(const std::filesystem::path &file_path) {
#ifdef _WIN32
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file_path, ec)) return false;
    std::filesystem::path full = std::filesystem::weakly_canonical(file_path, ec);
    if (ec) full = file_path;
    std::wstring param = L"/select,\"" + full.wstring() + L"\"";
    HINSTANCE res = ShellExecuteW(NULL, L"open", L"explorer.exe", param.c_str(), NULL, SW_SHOWNORMAL);
    return (INT_PTR)res > 32;
#else
    (void)file_path;
    return false;
#endif
}
static bool locate_game_log(void) {
    std::filesystem::path root = std::filesystem::u8path(rt_data_root());
    std::filesystem::path play_log = root / "logs" / "play.log";
    if (select_file_in_explorer(play_log)) return true;
    // (Run 208e) a start without a console (a double click) logs to <stem>.log next to the program instead
    if (select_file_in_explorer(root / (std::string(MP4_HOST_STEM) + ".log"))) return true;
    std::error_code ec;
    g_locate_log_has_dir = std::filesystem::is_directory(root / "logs", ec);
    g_locate_log_has_host = std::filesystem::is_regular_file(root / (std::string(MP4_HOST_STEM) + ".log"), ec);
    g_locate_log_msg = "No session log exists at logs\\play.log yet. A session log is created the first time you launch "
                       "the game from this launcher.";
    return false;
}
// Retain legacy std::filesystem template instantiations in mp4recomp.dll.a without invoking legacy
// Explorer/URL helpers at runtime (DIAG-01B uses pinned folder-only PIDL actions in diag_ui.h).
static __attribute__((used)) void mp4_diag_abi_keep(bool run, std::vector<std::string> *v) {
    if (!run) return;
    reveal_folder("logs");
    (void)locate_game_log();
    if (v && !v->empty()) v->erase(v->begin());
#ifdef _WIN32
    auto sd = mp4_prepare_status_dir();
    std::string pl = sd.empty() ? std::string() : (sd / L"prepare.log").u8string();
    (void)pl;
#endif
}

static SDL_Window *g_launcher_win;
#include "dlaa_ui.h"  // (Settings > Video: the optional NVIDIA DLAA module)
static bool g_files_deleted;  // kept for compatibility

// ---- the pages
enum Tab { TAB_PLAY, TAB_SAVES, TAB_SETTINGS, TAB_ABOUT, TAB_DIAGNOSTICS, N_TABS };
// UX-2: Visible launcher tabs in stable-ID order. TAB_SAVES and its unavailable page are kept intact
// below; to restore Saves (or reuse this slot later), reinsert TAB_SAVES into k_header_tabs and k_cycle_tabs.
static const int k_header_tabs[] = {TAB_PLAY, TAB_SETTINGS, TAB_ABOUT};
static const int k_cycle_tabs[] = {TAB_PLAY, TAB_SETTINGS, TAB_ABOUT, TAB_DIAGNOSTICS};
static const char *tab_label(int tab) {
    switch (tab) {
    case TAB_PLAY: return "PLAY";
    case TAB_SAVES: return "SAVES";
    case TAB_SETTINGS: return "SETTINGS";
    case TAB_ABOUT: return "ABOUT";
    case TAB_DIAGNOSTICS: return "DIAGNOSTICS";
    default: return "";
    }
}
static bool tab_is_visible(int tab) {
    for (int id : k_cycle_tabs) if (id == tab) return true;
    return false;
}
static int g_tab = TAB_PLAY;
#include "update_ui.h"  // (REL-01E: local updates, recovery & rollback)
static int g_settings_tab = 0;       // UIX 2.0 Settings sidebar: 0=Game, 1=Controls, 2=Audio, 3=Video (Diagnostics promoted to header)
static bool g_settings_focus_body = false;

// Windows-only one-click Steam registration. Same program file (mp4recomp.exe), no second launcher.
#ifdef _WIN32
extern "C" int za_steam_register_self(char *message, size_t capacity);
struct SteamRegistrationResult { int code; std::string message; };
static std::future<SteamRegistrationResult> g_steam_job;
static int g_steam_state = 0; // 0=ready, 1=working, 2=completed, 3=already there, 4=error
static std::string g_steam_registration_message;
static void poll_steam_registration(void) {
    if (g_steam_state == 1 && g_steam_job.valid() &&
        g_steam_job.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        auto result = g_steam_job.get();
        g_steam_registration_message = result.message;
        g_steam_state = result.code == 0 ? 2 : result.code == 1 ? 3 : 4;
    }
}
static void start_steam_registration(void) {
    if (g_steam_state == 1) return;
    g_steam_registration_message.clear();
    g_steam_state = 1;
    // A future from std::async waits at process shutdown, protecting in-flight Steam edits.
    g_steam_job = std::async(std::launch::async, []() -> SteamRegistrationResult {
        char message[1024] = {};
        int status = za_steam_register_self(message, sizeof(message));
        return {status, message};
    });
}
#endif
static bool g_changing_folder;  // Play page / Settings > Game: user picked a new folder or requested change
static bool g_focus_play;       // put the controller's cursor on PLAY (opening, back from a page)

// a status line's kind for the bottom bar
struct Status { ImU32 dot; std::string text; };

// UIX 2.0 kicker with leading 24px violet horizontal rule (Design Kit v2.0)
static float draw_kicker(ImDrawList *dl, float x, float y, const char *kicker, bool with_rule = true) {
    float kh = text_size(F_NAV, 11, "A").y;
    if (with_rule) {
        dl->AddLine(P(x, y + kh * 0.5f), P(x + 24, y + kh * 0.5f), IM_COL32(196, 93, 255, 255), 1.3f * g_s);
        x += 33;
    }
    tracked(dl, F_NAV, 11, x, y, C_GOLD_HI, kicker, 2.4f);
    return kh;
}
static float page_title(ImDrawList *dl, float x, float y, const char *kicker, const char *title, const char *desc = NULL) {
    float cy = y;
    if (kicker && *kicker) cy += draw_kicker(dl, x, cy, kicker, true) + 7;
    cy += text(dl, F_H2, 32, x, cy, C_TEXT, title).y + 6;
    if (desc && *desc) cy += text(dl, F_BODY, 14, x, cy, C_SOFT, desc, 660).y;
    return cy - y;
}

static std::string shorten_path(const std::string &p, size_t max_chars) {
    if (p.size() <= max_chars) return p;
    return std::string("\xe2\x80\xa6") + p.substr(p.size() - (max_chars - 2));
}

// UIX 2.0 Morph Ball preparation view (centered over space.jpg, monotonic time, truthful progress)
static void draw_morphball_compile(ImDrawList *dl, float top_y, float bot_y, bool running, bool complete, bool blocked,
                                   bool &want_continue, bool &want_retry, bool &want_logs, bool &want_back) {
    want_continue = want_retry = want_logs = want_back = false;
    bool reduced = launcher_reduced_motion();
    double t_now = (double)SDL_GetTicks() / 1000.0;
    if (g_mp4_test_compile) t_now = 1.65;  // deterministic pose for visual QA capture
    if (g_mp4_test_complete) t_now = 1.65;

    float comp_t = 0.0f;
    if (complete) {
        if (g_mp4_test_complete) comp_t = 0.25f;
        else if (g_mp4_complete_ms) comp_t = (float)(SDL_GetTicks() - g_mp4_complete_ms) / 1000.0f;
        else comp_t = 1.0f;
    }

    float cx = W_ * 0.5f;
    float mid_h = bot_y - top_y;
    float base_y = top_y + fmaxf(14.0f, (mid_h - 520.0f) * 0.42f);

    // Centered kicker (no leading rule, per v0.3 .compile .kicker:before { display: none })
    const char *kicker_txt = complete ? "MP4RECOMP  \xe2\x80\xa2  READY" : blocked ? "MP4RECOMP  \xe2\x80\xa2  STOPPED"
                                                                                   : "MP4RECOMP  \xe2\x80\xa2  PREPARATION";
    ImVec2 ks = tracked_size(F_NAV, 11, kicker_txt, 2.6f);
    tracked(dl, F_NAV, 11, cx - ks.x * 0.5f, base_y, blocked ? C_RED : C_GOLD_HI, kicker_txt, 2.6f);

    // Compute real progress first so the Morph Ball's pulsing neon seam responds directly to the progress bar.
    // UIX-03: LINKING_ABI and VALIDATING have no fixed step denominator -> indeterminate scanner, never stuck at 99%
    // and never showing 100% / Complete until READY (post-validation).
    const bool stage_linking = (g_mp4_test_stage == 1) || (!g_mp4_test_compile && !complete && !blocked && g_mp4_stage == "LINKING_ABI");
    const bool stage_validating = (g_mp4_test_stage == 2) || (!g_mp4_test_compile && !complete && !blocked && g_mp4_stage == "VALIDATING");
    const bool stage_indet = stage_linking || stage_validating;
    bool has_ratio = complete || g_mp4_test_compile || (!stage_indet && g_mp4_units_total > 0);
    float frac = complete ? 1.0f
               : g_mp4_test_compile ? 0.68f
               : (has_ratio && g_mp4_units_total > 0 ? fminf(1.0f, (float)g_mp4_units_done / (float)g_mp4_units_total) : 0.0f);

    // Enhanced Morph Ball orb scene with progress-responsive pulsing emissive seam on the rotating orb,
    // stretched horizontal energy lighting, pedestal light wash, rim sheen, and dual tilted orbit rings
    mp4_uix::MorphBallParams mb = {};
    mb.center = P(cx, base_y + 148.0f);
    mb.scale = g_s;
    mb.orb_tex = g_tex_morphball.id;
    mb.orb_emi_tex = g_tex_morphball_emi.id;
    mb.orb_bloom_tex = g_tex_morphball_bloom.id;
    mb.t_sec = t_now;
    mb.progress = has_ratio ? frac : -1.0f;
    mb.active = running || g_mp4_test_stage > 0;
    mb.complete = complete;
    mb.blocked = blocked;
    mb.reduced_motion = reduced;
    mb.complete_t = comp_t;
    mp4_uix::draw_morphball_orb(dl, mb);

    // Heading & real status description
    float ty = base_y + 286.0f;
    const char *heading = complete ? "PREPARATION COMPLETE"
                        : blocked ? "PREPARATION STOPPED"
                        : stage_linking ? "LINKING GAME LIBRARY"
                        : stage_validating ? "VALIDATING INSTALLATION"
                        : "PREPARING GAME";
    ImVec2 hs = tracked_size(F_H2, 24, heading, 3.0f);
    tracked(dl, F_H2, 24, cx - hs.x * 0.5f, ty, blocked ? C_RED : C_TEXT, heading, 3.0f);
    ty += hs.y + 8.0f;

#ifdef _WIN32
    char module_line[480] = "";  // (REL-01C: the optional module chosen before Prepare, made after it - never in Play's way)
    if (complete) dlaa_auto_text(module_line, sizeof module_line);
    const bool module_busy = *module_line && dlaa_running(), module_restart = *module_line && dlaa_restart_needed();
#else
    const char *module_line = "";
    const bool module_busy = false, module_restart = false;
#endif
    const char *stage_desc_c = stage_linking ? "Linking compiled units into the native Windows game library"
                             : stage_validating ? "Verifying compiled game library and activating installation"
                             : g_mp4_test_compile ? "Compiling the game's code for Windows"
                             : mp4_stage_name(g_mp4_stage);
    std::string desc = complete ? "Game files validated and native library ready."
                     : blocked  ? g_mp4_job_state
                     : std::string(stage_desc_c);
    ImVec2 ds2 = text_size(F_BODY, 14, desc.c_str(), 580.0f);
    text(dl, F_BODY, 14, cx - fminf(ds2.x, 580.0f) * 0.5f, ty, blocked ? C_RED : IM_COL32(198, 180, 220, 255),
         desc.c_str(), 580.0f);
    ty += ds2.y + 16.0f;

    // Progress bar (560x16, shared UIX 2.0 violet bar)
    float bw = fminf(560.0f, W_ - 120.0f), bh = 16.0f, bx = cx - bw * 0.5f;
    bool bar_moving = !has_ratio && (running || g_mp4_test_stage > 0);
    float bar_frac = frac;
#ifdef _WIN32
    if (module_busy) {
        bar_moving = !g_dlaa_total;
        bar_frac = g_dlaa_total ? (float)g_dlaa_done / (float)g_dlaa_total : 0.0f;
    }
#endif
    mp4_uix::draw_uix_progress_bar(dl, P(bx, ty), P(bx + bw, ty + bh), g_s, bar_frac, bar_moving, blocked, t_now, reduced);

    // Progress label row (Science Gothic Bold for percentage per HowToUse.txt)
    ty += bh + 10.0f;
    std::string left_lbl, right_lbl;
    if (complete) {
        left_lbl = "All preparation stages verified";
        right_lbl = "100%";
#ifdef _WIN32
        if (module_busy) {  // the bar is the module's meanwhile
            left_lbl = module_line, right_lbl.clear();
            if (g_dlaa_total) {
                char pbuf[24];
                snprintf(pbuf, sizeof pbuf, "%d%%", (int)((uint64_t)g_dlaa_done * 100 / g_dlaa_total));
                right_lbl = pbuf;
            }
        }
#endif
    } else if (blocked) {
        left_lbl = "See Diagnostics for detailed log";
        right_lbl = "STOPPED";
    } else if (g_mp4_test_compile) {
        left_lbl = "Compiling native units (553 / 813 files)";
        right_lbl = "68%";
    } else if (has_ratio) {
        char buf[96], pbuf[24];
        if (g_mp4_stage == "COMPILING_NATIVE" && g_mp4_units_total > 5 && g_mp4_units_done >= g_mp4_units_total - 5)
            snprintf(buf, sizeof buf, "Finishing heavy units (%u / %u files — linking follows)", g_mp4_units_done, g_mp4_units_total);
        else if (g_mp4_stage == "COMPILING_NATIVE")
            snprintf(buf, sizeof buf, "Compiling native units (%u / %u files)", g_mp4_units_done, g_mp4_units_total);
        else
            snprintf(buf, sizeof buf, "Stage progress (%u / %u)", g_mp4_units_done, g_mp4_units_total);
        int pct_int = (int)(frac * 100.0f);
        if (g_mp4_stage == "COMPILING_NATIVE" && g_mp4_units_done < g_mp4_units_total && pct_int >= 100) pct_int = 99;
        snprintf(pbuf, sizeof pbuf, "%d%%", pct_int);
        left_lbl = buf;
        right_lbl = pbuf;
    } else {
        left_lbl = stage_linking ? "Linking native game library (pending validation)"
                 : stage_validating ? "Validating build and promoting installation"
                 : "Working (stage progress indeterminate)";
        if (g_mp4_started_ms) {
            uint64_t el = ((g_mp4_finished_ms ? g_mp4_finished_ms : SDL_GetTicks()) - g_mp4_started_ms) / 1000;
            char tbuf[32];
            snprintf(tbuf, sizeof tbuf, "%llu:%02llu", (unsigned long long)(el / 60), (unsigned long long)(el % 60));
            right_lbl = tbuf;
        } else if (g_mp4_test_stage > 0) {
            right_lbl = stage_linking ? "LINKING" : "VALIDATING";
        }
    }
    text(dl, F_BODY, 12.5f, bx, ty, IM_COL32(199, 172, 217, 255), left_lbl.c_str());
    if (!right_lbl.empty()) {
        ImVec2 rs = text_size(F_H2, 15, right_lbl.c_str());
        text(dl, F_H2, 15, bx + bw - rs.x, ty - 2.0f, blocked ? C_RED : C_TEXT, right_lbl.c_str());
    }

    // 6-stage indicator row: CHECK · IMPORT · GENERATE · COMPILE · LINK & VERIFY · READY
    ty += 30.0f;
    static const char *const st_names[6] = {"CHECK", "IMPORT", "GENERATE", "COMPILE", "LINK & VERIFY", "READY"};
    int active_idx = complete ? 5
                   : g_mp4_test_compile ? 3
                   : stage_indet ? 4
                   : (mp4_active_stage(g_mp4_stage) - 1);
    if (active_idx < 0) active_idx = 0;
    if (active_idx > 5) active_idx = 5;
    float total_sw = 0.0f, st_gap = 18.0f;
    float sws[6];
    for (int i = 0; i < 6; ++i) {
        sws[i] = tracked_size(F_NAV, 10.5f, st_names[i], 1.2f).x;
        total_sw += sws[i] + (i < 5 ? st_gap : 0.0f);
    }
    float sx = cx - total_sw * 0.5f;
    for (int i = 0; i < 6; ++i) {
        bool is_done = complete || i < active_idx;
        bool is_cur = !complete && i == active_idx;
        ImU32 sc = is_cur ? (blocked ? C_RED : C_INK) : is_done ? IM_COL32(200, 145, 255, 255) : IM_COL32(131, 115, 143, 255);
        if (is_cur && !blocked)
            dl->AddRectFilled(P(sx - 6, ty - 3), P(sx + sws[i] + 6, ty + 16), IM_COL32(194, 107, 255, 36), 4.0f * g_s);
        tracked(dl, F_NAV, 10.5f, sx, ty, sc, st_names[i], 1.2f);
        sx += sws[i] + st_gap;
    }

    // Action row below stages
    ty += 32.0f;
    if (complete) {
        float cw = 180.0f, bx0 = cx - (module_restart ? cw + 6.0f : cw * 0.5f);
#ifdef _WIN32
        if (module_restart) {
            if (button("##mp4_restart", "RESTART", bx0, ty, cw, 42, BTN_PRIMARY, true, IC_NONE, F_BTN, 14, true)) dlaa_restart();
            bx0 += cw + 12.0f;
        }
#endif
        if (button("##mp4_continue", "CONTINUE", bx0, ty, cw, 42, module_restart ? BTN_SECONDARY : BTN_PRIMARY, true, IC_NONE,
                   F_BTN, 14, !module_restart))
            want_continue = true;
        if (*module_line) {
            const char *note = module_busy ? "You can continue and play now. DLAA is added while MP4ReCOMP stays open." : module_line;
            ImVec2 ns = text_size(F_SMALL, 12.0f, note, 560.0f);
            text(dl, F_SMALL, 12.0f, cx - fminf(ns.x, 560.0f) * 0.5f, ty + 52.0f, module_restart || module_busy ? C_SOFT : C_MUTED, note, 560.0f);
        }
    } else if (blocked) {
        float bw1 = 120.0f, bw2 = 148.0f, bw3 = 100.0f, gap = 12.0f;
        float sx0 = cx - (bw1 + bw2 + bw3 + 2 * gap) * 0.5f;
        if (button("##mp4_retry", "RETRY", sx0, ty, bw1, 40, BTN_PRIMARY)) want_retry = true;
        if (button("##mp4_err_logs", "VIEW LOGS", sx0 + bw1 + gap, ty, bw2, 40, BTN_SECONDARY, true, IC_EXTERNAL)) want_logs = true;
        if (button("##mp4_err_back", "BACK", sx0 + bw1 + bw2 + 2 * gap, ty, bw3, 40, BTN_SECONDARY)) want_back = true;
    } else {
        const char *note = "Preparation is running locally. You can cancel safely — verified progress is kept so you can resume later.";
        ImVec2 ns = text_size(F_SMALL, 11.5f, note);
        text(dl, F_SMALL, 11.5f, cx - ns.x * 0.5f, ty + 2, C_MUTED, note);
        float bw_c = 128.0f, bw_l = 128.0f, bgap = 12.0f;
        float bx0 = cx - (bw_c + bw_l + bgap) * 0.5f;
#ifdef _WIN32
        if (button("##mp4_cancel", "CANCEL", bx0, ty + 24.0f, bw_c, 34, BTN_SECONDARY, g_mp4_job_process != NULL, IC_NONE, F_LABEL, 12.5f))
            ImGui::OpenPopup("##mp4_cancel_confirm");
        if (begin_question("##mp4_cancel_confirm", g_s)) {
            ImGui::PushTextWrapPos(520 * g_s);
            popup_heading("Cancel preparation?");
            ImGui::TextWrapped("This will safely stop the preparation step. Verified game files and compiled progress "
                               "are kept so you can resume later. Any existing working installation will not be changed.");
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 14 * g_s));
            if (popup_primary_button("Stop preparation", ImVec2(190 * g_s, 40 * g_s))) {
                ImGui::CloseCurrentPopup();
                mp4_cancel_running_prepare();
            }
            ImGui::SameLine();
            if (ImGui::Button("Keep running", ImVec2(140 * g_s, 40 * g_s)) ||
                ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                ImGui::CloseCurrentPopup();
            end_question();
        }
#endif
        if (button("##mp4_run_logs", "VIEW LOGS", bx0 + bw_c + bgap, ty + 24.0f, bw_l, 34, BTN_GHOST, true, IC_EXTERNAL, F_LABEL, 12.5f))
            want_logs = true;
    }
}

// MP4-UI-02 (main.c): the game folder the start screen ended on - Prepare may have set one up while it was open
extern "C" const char *launcher_root(void) { return g_root.c_str(); }

extern "C" void launcher_run(const char *root) {
    g_root = root;
    g_start_screen = 1;
    settings_load();
    lang_update();
    static bool update_checked;  // (once per launch, not again after a "Title screen" reboot)
    // MP4 fork: no update channel exists. Never query or offer ZA upstream releases.
    if (false && !update_checked && !getenv("LARECOMP_NO_UPDATE_CHECK") && !strstr(LARECOMP_VERSION, "-custom.")) {
        update_checked = true;
        pthread_t t;
        if (pthread_create(&t, NULL, update_thread, NULL) == 0) pthread_detach(t);
    }
    ui_window_init();
    SDL_Window *win = ui_window();
    g_launcher_win = win;
    input_mouse_release(win);  // (back from the game: its mouse camera held the cursor)
#ifdef __APPLE__
    CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    id<MTLCommandQueue> queue = [dev newCommandQueue];
#endif

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    // Fonts belong to this ImGui context: reload on every launcher entry (handles quit-to-launcher cleanly).
    g_font_small = g_font_menu = g_font_title = NULL;
    F_BODY = F_SMALL = F_LABEL = F_NAV = F_H2 = F_H1 = F_BTN = NULL;
    // Latin-1 + em-dash, ellipsis, guillemets, arrows, checkmark, triangles, bullet
    static const ImWchar ranges[] = {0x20, 0xFF, 0x2014, 0x2014, 0x2022, 0x2022, 0x2026, 0x2026, 0x2039, 0x203A,
                                     0x2192, 0x2192, 0x2197, 0x2197, 0x25B6, 0x25B8, 0x2713, 0x2713, 0};
    {   // UIX 2.0 Typography (HowToUse.txt): Science Gothic (title, nav, headings, Morph Ball %) + Exo 2 (settings,
        // descriptions, buttons, status, popups). Falls back to Segoe UI if font files are absent.
        char sg_med_buf[1100], sg_bold_buf[1100], exo_reg_buf[1100], exo_semi_buf[1100], exo_bold_buf[1100];
        std::string sg_med = rt_resource("ScienceGothic-Medium.ttf", "third_party/fonts/ScienceGothic/ScienceGothic-Medium.ttf", sg_med_buf, sizeof sg_med_buf) ? sg_med_buf : "";
        std::string sg_bold = rt_resource("ScienceGothic-Bold.ttf", "third_party/fonts/ScienceGothic/ScienceGothic-Bold.ttf", sg_bold_buf, sizeof sg_bold_buf) ? sg_bold_buf : "";
        std::string exo_reg = rt_resource("Exo2-Regular.ttf", "third_party/fonts/Exo2/Exo2-Regular.ttf", exo_reg_buf, sizeof exo_reg_buf) ? exo_reg_buf : "";
        std::string exo_semi = rt_resource("Exo2-SemiBold.ttf", "third_party/fonts/Exo2/Exo2-SemiBold.ttf", exo_semi_buf, sizeof exo_semi_buf) ? exo_semi_buf : "";
        std::string exo_bold = rt_resource("Exo2-Bold.ttf", "third_party/fonts/Exo2/Exo2-Bold.ttf", exo_bold_buf, sizeof exo_bold_buf) ? exo_bold_buf : "";
        const char *env_font = getenv("LARECOMP_LAUNCHER_FONT");
        if (!env_font && !sg_bold.empty() && !exo_reg.empty()) {
            const char *nav_f = !sg_med.empty() ? sg_med.c_str() : sg_bold.c_str();
            const char *disp_f = sg_bold.c_str();
            const char *body_f = exo_reg.c_str();
            const char *semi_f = !exo_semi.empty() ? exo_semi.c_str() : body_f;
            const char *bold_f = !exo_bold.empty() ? exo_bold.c_str() : semi_f;
            ImFontConfig cfg;
            cfg.OversampleH = 2;
            g_font_small = io.Fonts->AddFontFromFileTTF(semi_f, 30, &cfg, ranges);
            g_font_menu = io.Fonts->AddFontFromFileTTF(disp_f, 48, &cfg, ranges);
            (void)io.Fonts->AddFontFromFileTTF(body_f, 30, &cfg, ranges);  // DIAG-01B.1: 30px Exo 2 Regular for option_rows descriptions
            g_fb = 1.0f;
            auto add = [&](const char *p, float units) { return io.Fonts->AddFontFromFileTTF(p, units * 1.5f, &cfg, ranges); };
            F_SMALL = add(body_f, 12.5f);
            F_BODY = add(body_f, 15.0f);
            F_LABEL = add(semi_f, 15.0f);
            F_NAV = add(nav_f, 13.0f);
            F_H2 = add(disp_f, 28.0f);
            F_BTN = add(bold_f, 16.0f);
            F_H1 = add(disp_f, 52.0f);
            fprintf(stderr, "[launcher] fonts: Science Gothic + Exo 2\n");
        } else if (!env_font && file_exists("C:/Windows/Fonts/segoeui.ttf") && file_exists("C:/Windows/Fonts/segoeuib.ttf")) {
            const char *reg = "C:/Windows/Fonts/segoeui.ttf", *bold = "C:/Windows/Fonts/segoeuib.ttf";
            g_font_small = io.Fonts->AddFontFromFileTTF(bold, 30, NULL, ranges);
            g_font_menu = io.Fonts->AddFontFromFileTTF(bold, 50, NULL, ranges);
            g_fb = 1.0f;
            auto add = [&](const char *p, float units) { return io.Fonts->AddFontFromFileTTF(p, units * 1.5f, NULL, ranges); };
            F_SMALL = add(reg, 12.5f), F_BODY = add(reg, 15), F_LABEL = add(bold, 15), F_NAV = add(bold, 13),
            F_H2 = add(bold, 28), F_BTN = add(bold, 16), F_H1 = add(bold, 52);
            fprintf(stderr, "[launcher] fonts: Segoe UI fallback\n");
        }
    }
    if (!g_font_menu) {
        char baloo[1024];
        std::string own = rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo) ? baloo : "";
        const char *fonts[] = {getenv("LARECOMP_LAUNCHER_FONT") ? getenv("LARECOMP_LAUNCHER_FONT") : "",
                               own.c_str(), "fonts/nintendo_udsgr_std_003.ttf", "/System/Library/Fonts/Avenir Next.ttc",
                               "/System/Library/Fonts/Helvetica.ttc", "C:/Windows/Fonts/segoeui.ttf"};
        for (const char *p : fonts) {
            if (g_font_menu || !*p || !file_exists(p)) continue;
            bool b2 = p == own.c_str() || getenv("LARECOMP_LAUNCHER_FONT");
            g_font_small = io.Fonts->AddFontFromFileTTF(p, 30 * (b2 ? 1.75f : 1), NULL, ranges);
            g_font_menu = io.Fonts->AddFontFromFileTTF(p, 52 * (b2 ? 1.85f : 1), NULL, ranges);
            g_fb = b2 ? 1.5f : 1.0f;
            auto add = [&](float units) { return io.Fonts->AddFontFromFileTTF(p, units * g_fb * 1.5f, NULL, ranges); };
            F_SMALL = add(13), F_BODY = add(15), F_LABEL = add(15), F_NAV = add(13), F_H2 = add(28), F_BTN = add(16), F_H1 = add(52);
        }
    }
    if (!g_font_menu) {
        g_font_small = g_font_menu = io.Fonts->AddFontDefault();
        F_BODY = F_SMALL = F_LABEL = F_NAV = F_H2 = F_H1 = F_BTN = g_font_small;
    }
    g_font_title = g_font_menu;
    ImGuiStyle &st = ImGui::GetStyle();
    st.Colors[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(113.f/255.f, 54.f/255.f, 165.f/255.f, 0.32f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(169.f/255.f, 31.f/255.f, 59.f/255.f, 0.45f);
    st.Colors[ImGuiCol_NavCursor] = ImVec4(212.f/255.f, 147.f/255.f, 255.f/255.f, 1.f);
    st.Colors[ImGuiCol_FrameBg] = ImVec4(23.f/255.f, 16.f/255.f, 31.f/255.f, 1.f);
    st.Colors[ImGuiCol_FrameBgHovered] = ImVec4(56.f/255.f, 32.f/255.f, 72.f/255.f, 1.f);
    st.Colors[ImGuiCol_FrameBgActive] = ImVec4(113.f/255.f, 54.f/255.f, 165.f/255.f, 0.65f);
    st.Colors[ImGuiCol_Border] = ImVec4(101.f/255.f, 65.f/255.f, 121.f/255.f, 0.6f);
    st.Colors[ImGuiCol_Button] = ImVec4(32.f/255.f, 23.f/255.f, 41.f/255.f, 1.f);
    st.Colors[ImGuiCol_ButtonHovered] = ImVec4(56.f/255.f, 32.f/255.f, 72.f/255.f, 1.f);
    st.Colors[ImGuiCol_ButtonActive] = ImVec4(169.f/255.f, 31.f/255.f, 59.f/255.f, 0.85f);
    st.FrameRounding = 5;
    st.WindowRounding = 9;
#ifdef __APPLE__
    ImGui_ImplSDL3_InitForMetal(win);
    ImGui_ImplMetal_Init(dev);
#else
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
    launcher_art_load();
#endif
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

    {   // MP4-UI-02: the folder Prepare set up (mp4-game.txt), when the given root has no game files
        char game[1100], dll[1100];
        if (!file_exists(g_root + "/exefs/main") && mp4_game_pointer(game, sizeof game, dll, sizeof dll)) g_root = game;
    }
    std::string status = check_game_files(g_root);
    fprintf(stderr, "[launcher] game files %s: %s\n", rt_redact(g_root.c_str()), status.empty() ? "ready" : rt_redact(status.c_str()));
#ifdef _WIN32
    mp4_preflight_reset();
    mp4_health_refresh();
    mp4_upd_insp_reset();
    mp4_upd_refresh();
#endif
    if (win) SDL_SetWindowTitle(win, "MP4ReCOMP");  // UIX-03 Option A: reset title bar on launcher entry/return
    if (status.empty() && prompts_wanted()) make_prompts(false);
    g_tab = TAB_PLAY, g_focus_play = true, g_changing_folder = false;
    g_mp4_compile_view = false, g_mp4_compile_complete = false, g_mp4_complete_ms = 0;
    g_mp4_test_compile = false, g_mp4_test_complete = false, g_mp4_test_stage = 0;
    g_save_scanned = false;
    g_selected_backups.clear();
    bool play = false;
    // LARECOMP_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page:
    // play / setup / compiling / complete / saves / about / diag / settings[:0..4] / settings:3:dlaa[row|lock] / tip / aspect
    // setup:dlaa: the DLAA dialog as opened there; complete:dlaa1..3: the module step after Prepare (busy, failed, done)
    long shot_at = getenv("LARECOMP_LAUNCHER_SHOT") ? atol(getenv("LARECOMP_LAUNCHER_SHOT")) : 0, frame = 0;
    bool test_busy = false, test_shader_prep = false;
    if (shot_at) {
#ifdef __APPLE__
        layer.framebufferOnly = NO;
#endif
        const char *spec = getenv("LARECOMP_LAUNCHER_SHOT"), *pg = strchr(spec, ':');
        if (pg && !strncmp(pg + 1, "saves", 5) && tab_is_visible(TAB_SAVES)) g_tab = TAB_SAVES;
        if (pg && !strncmp(pg + 1, "about", 5)) g_tab = TAB_ABOUT;
        if (pg && !strncmp(pg + 1, "diag", 4)) g_tab = TAB_DIAGNOSTICS;
        if (pg && !strncmp(pg + 1, "settings", 8)) {
            g_tab = TAB_SETTINGS;
            if (pg[9] == ':' && isdigit((unsigned char)pg[10])) {
                int st_idx = atoi(pg + 10);
                if (st_idx >= 0 && st_idx < 4) g_settings_tab = st_idx;
#ifdef _WIN32
                g_dlaa_test_lock = strstr(pg + 10, ":dlaalock") != NULL;
                g_dlaa_test_row = strstr(pg + 10, ":dlaa") != NULL && !g_dlaa_test_lock;
                g_dlaa_test = g_dlaa_test_row && !strstr(pg + 10, ":dlaarow");
                g_mp4_upd_test_scroll = strstr(pg + 10, ":update") != NULL;
#endif
            }
        }
        if (pg && !strncmp(pg + 1, "setup", 5)) g_changing_folder = true;
        if (pg && !strncmp(pg + 1, "compiling", 9)) g_mp4_compile_view = true, g_mp4_test_compile = true;
        if (pg && !strncmp(pg + 1, "linking", 7)) g_mp4_compile_view = true, g_mp4_test_stage = 1;
        if (pg && !strncmp(pg + 1, "validating", 10)) g_mp4_compile_view = true, g_mp4_test_stage = 2;
        if (pg && !strncmp(pg + 1, "complete", 8)) g_mp4_compile_view = true, g_mp4_compile_complete = true, g_mp4_test_complete = true;
#ifdef _WIN32
        if (pg && !strcmp(pg + 1, "setup:dlaa")) g_dlaa_test = true;
        if (pg && !strncmp(pg + 1, "complete:dlaa", 13)) {
            g_dlaa_test_view = atoi(pg + 14);
            snprintf(g_dlaa_stage, sizeof g_dlaa_stage, "%s", g_dlaa_test_view == 1 ? "DLAA_DOWNLOADING" : g_dlaa_test_view == 2 ? "BLOCKED" : "READY");
            snprintf(g_dlaa_category, sizeof g_dlaa_category, "DLAA_DOWNLOAD_FAILED");
            if (g_dlaa_test_view == 1) g_dlaa_done = 27 << 10, g_dlaa_total = 61 << 10;
        }
#endif
        if (pg && !strncmp(pg + 1, "shaderprep", 10)) test_shader_prep = true;
        if (pg && !strncmp(pg + 1, "extracting", 10)) test_busy = true;
        if (pg && !strncmp(pg + 1, "fail", 4)) g_changing_folder = true, set_failure(atoi(pg + 5));
        if (pg && !strncmp(pg + 1, "tip", 3)) g_settings.aspect_asked = true, g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strncmp(pg + 1, "aspect", 6)) g_settings.aspect_asked = g_settings.menu_tip_seen = false, g_tip_test = true;
    }

    static int runs;  // (test: =once - only the first time, so a "Title screen" reboot lands on the start screen)
    const char *ap = getenv("LARECOMP_LAUNCHER_AUTOPLAY");
    long ap_frames = ap && atol(ap) > 0 && status.empty() ? atol(ap) : 0;
    if (ap && !ap_frames && status.empty() && !(runs && !strcmp(ap, "once"))) play = true;
    runs++;
#ifdef _WIN32
    // The installed application never runs the legacy package importer, even under test overrides.
    bool legacy_setup = mp4_install_path().empty();
#else
    bool legacy_setup = true;
#endif
    if (legacy_setup) if (const char *t = getenv("LARECOMP_LAUNCHER_EXTRACT")) {
        g_src = t;
        g_busy = true;
        extract_thread(NULL);
        fprintf(stderr, "[launcher] setup: %s -> %s\n%s\n", g_job.c_str(),
                check_game_files(g_root).empty() ? "READY" : "NOT READY", g_job_hint.c_str());
        exit(0);
    }
    if (legacy_setup) if (const char *t = getenv("LARECOMP_LAUNCHER_SETUP")) {
        g_src = t;
        g_busy = true;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
#if defined(_WIN32) && defined(MP4_REL01B_QA)
    // Private test build only. Drive the same selection, job, status polling and final verification as Prepare.
    const char *qa_folder = getenv("MP4_REL01B_PREPARE");
    if (qa_folder && !legacy_setup) {
        const char *folders[] = {qa_folder, nullptr};
        mp4_picked_folder(nullptr, folders, 0);
        g_mp4_compile_view = mp4_start_experiment();
    }
#endif
    static bool typed_before;
    bool was_on_diag = false;
    while (!play) {
        menu_apply_window_requests(win);  // (the Video tab's Fullscreen / Resolution)
        if (g_files_deleted) {
            g_files_deleted = false;
            status = check_game_files(g_root);
            if (!status.empty()) { bind_capture_cancel(); settings_save(); g_tab = TAB_PLAY; }
        }
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        pthread_mutex_unlock(&g_lock);
#ifndef __APPLE__
        vk_ui_beat("the start screen");
#endif
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (g_tab == TAB_SETTINGS && bind_capture_event(&e)) continue;
            if (e.type == SDL_EVENT_DROP_FILE && e.drop.data) {
                std::string path = e.drop.data;
                if ((g_tab == TAB_PLAY || (g_tab == TAB_SETTINGS && g_settings_tab == 0)) && !busy) {
#ifdef _WIN32
                    if (!g_mp4_job_process) {
                        pthread_mutex_lock(&g_mp4_pick_lock);
                        g_mp4_selected_folder = is_dir(path) ? path : path.substr(0, path.find_last_of("/\\"));
                        g_mp4_folder_changed = true;
                        pthread_mutex_unlock(&g_mp4_pick_lock);
                    }
#endif
                }
                continue;
            }
            if (!launcher_pad_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) {
#ifdef _WIN32
                mp4_preflight_reset();
                mp4_upd_insp_reset();
#endif
                mp4_diag_ui_shutdown(); settings_save(); exit(0);
            }
        }
#ifdef _WIN32
        {   // Shared game-folder change from Play or Settings > Game invalidates stale readiness immediately
            bool folder_changed = false;
            pthread_mutex_lock(&g_mp4_pick_lock);
            folder_changed = g_mp4_folder_changed;
            g_mp4_folder_changed = false;
            pthread_mutex_unlock(&g_mp4_pick_lock);
            if (folder_changed) {
                g_changing_folder = true;
                g_mp4_compile_view = false;
                g_mp4_compile_complete = false;
                g_mp4_stage = "SELECTING_FILES";
                g_mp4_category = "NONE";
                g_mp4_units_done = g_mp4_units_total = 0;
                g_mp4_started_ms = g_mp4_finished_ms = 0;
                if (!legacy_setup) {
                    pthread_mutex_lock(&g_mp4_pick_lock);
                    std::string pf_sel = g_mp4_selected_folder;
                    pthread_mutex_unlock(&g_mp4_pick_lock);
                    mp4_preflight_start(pf_sel);
                }
            }
        }
        mp4_preflight_poll();
        mp4_poll_experiment();
        dlaa_poll();
        mp4_upd_poll();
        if (g_mp4_ready_now) {  // Prepare finished READY: verify real game files + DLL before marking complete
            g_mp4_ready_now = false;
            char game[1100], dll[1100];
            if (mp4_game_pointer(game, sizeof game, dll, sizeof dll)) g_root = game;
            status = check_game_files(g_root);
            fprintf(stderr, "[launcher] game files %s: %s\n", rt_redact(g_root.c_str()), status.empty() ? "ready" : rt_redact(status.c_str()));
            if (status.empty()) {
                g_changing_folder = false;
                dlaa_after_prepare();
                if (g_mp4_compile_view) {
                    g_mp4_compile_complete = true;
                    g_mp4_complete_ms = SDL_GetTicks();
                } else {
                    g_focus_play = true;
                }
            } else {
                g_mp4_stage = "BLOCKED";
                g_mp4_category = "INCOMPLETE_STATUS";
                g_mp4_job_state = status;
                g_mp4_compile_complete = false;
            }
        }
#endif
#if defined(_WIN32) && defined(MP4_REL01B_QA)
        if (qa_folder && !legacy_setup && !g_mp4_job_process && !g_dlaa_proc) {
            bool verified = status.empty() && g_mp4_stage == "READY" && !g_changing_folder;
            mp4_diag_ui_shutdown();
            exit(verified ? 0 : 12);
        }
#endif
        static bool was_busy;
        if (was_busy && !busy) {
            status = check_game_files(g_root);
            if (status.empty()) g_changing_folder = false, g_focus_play = true;
        }
        was_busy = busy;
        busy |= test_busy;
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(50); continue; }

#ifdef __APPLE__
        int w, h;
        SDL_GetWindowSizeInPixels(win, &w, &h);
        layer.drawableSize = CGSizeMake(w, h);
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) { SDL_Delay(16); continue; }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = drawable.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.039, 0.035, 0.063, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_NewFrame(rp);
#else
        {
            static uint64_t next_frame;
            const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
            uint64_t period = (uint64_t)(1e9 / (dm && dm->refresh_rate > 1 ? dm->refresh_rate : 60.0f)), now = plat_now_ns();
            bool on_time = next_frame > now && next_frame - now <= period;
            if (on_time) plat_sleep_until_ns(next_frame);
            next_frame = (on_time ? next_frame : now) + period;
            static const float clear_col[4] = {0.039f, 0.035f, 0.063f, 1};
            if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }
            ImGui_ImplVulkan_NewFrame();
#endif
            ImGui_ImplSDL3_NewFrame();
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            float s = ds.y / 720.0f;
            g_s = s, g_o = ImVec2(0, 0), W_ = ds.x / s, H_ = 720;
            const float HDR_H = 74.0f, FTR_H = 44.0f;
            io.FontGlobalScale = s * 0.5f;  // (Settings sections and popups: fonts built at ~2x)
            bool typing = typed_before || ui_text_busy();
            bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);

#ifdef _WIN32
            bool mp4_running = (g_mp4_job_process != NULL) || g_mp4_test_compile;
            bool mp4_blocked = (!mp4_running && g_mp4_stage == "BLOCKED");
            bool mp4_complete = g_mp4_compile_complete || g_mp4_test_complete;
            bool show_compile = (g_tab == TAB_PLAY) && (mp4_running || g_mp4_compile_view || mp4_complete);
            const bool module_offer = !legacy_setup, module_busy = g_dlaa_proc != 0;  // (REL-01C: the optional DLAA module)
#else
            bool mp4_running = false, mp4_blocked = false, mp4_complete = false, show_compile = false;
            const bool module_offer = false, module_busy = false;
#endif

            ImDrawList *bg = ImGui::GetBackgroundDrawList();
            if (g_tab == TAB_PLAY && !show_compile && !busy) {
                draw_hero_bg(bg, ImVec2(0, 0), ds, HDR_H, FTR_H);
            } else {
                draw_space_bg(bg, ImVec2(0, 0), ds, HDR_H, FTR_H);
            }

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                                 ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::PopStyleVar();
            ImGui::SetScrollX(0), ImGui::SetScrollY(0);
            ImDrawList *dl = ImGui::GetWindowDrawList();

            // ---- top bar (UIX 2.0 header: helmet emblem, italic MP4ReCOMP, PLAY/SAVES/SETTINGS/ABOUT, dedicated DIAGNOSTICS)
            dl->AddRectFilledMultiColor(P(0, 0), P(W_, HDR_H), C_HEADER_L, C_HEADER_R, C_HEADER_R, C_HEADER_L);
            dl->AddLine(P(0, HDR_H), P(W_, HDR_H), C_HEADER_LINE, 1.0f * g_s);
            {
                float hx = 28.0f, hsz = 44.0f, hy = (HDR_H - hsz) * 0.5f;
                if (g_tex_helmet.id)
                    dl->AddImage((ImTextureID)g_tex_helmet.id, P(hx, hy), P(hx + hsz, hy + hsz));
                else
                    logo(dl, hx + 6, hy + 6, 32);
                float wx = hx + hsz + 10.0f;
                float wy = (HDR_H - text_size(F_H2, 23, "MP4").y) * 0.5f;
                wx += text_italic(dl, F_H2, 23, wx, wy, C_TEXT, "MP4").x;
                text_italic(dl, F_H2, 23, wx, wy, C_GOLD, "ReCOMP");
            }
            if (!tab_is_visible(g_tab)) g_tab = TAB_PLAY;
            const int N_MAIN_TABS = (int)(sizeof k_header_tabs / sizeof k_header_tabs[0]);
            const float TAB_TRACK = 1.4f, TAB_FS = 12.0f;
            float nav_w = 0;
            for (int i = 0; i < N_MAIN_TABS; ++i) nav_w += tracked_size(F_NAV, TAB_FS, tab_label(k_header_tabs[i]), TAB_TRACK).x + 34.0f;
            nav_w += (N_MAIN_TABS - 1) * 8.0f;
            const char *diag_t = "DIAGNOSTICS";
            float diag_w = tracked_size(F_NAV, 10.5f, diag_t, 1.2f).x + 24.0f;
            float right_edge = W_ - 28.0f;
            bool show_diag_hdr = right_edge - diag_w - 22.0f - nav_w >= 240.0f;
            float tx = (show_diag_hdr ? right_edge - diag_w - 22.0f : right_edge) - nav_w;
            if (tx < 240.0f) tx = 240.0f;
            int prev_tab = g_tab;
            for (int i = 0; i < N_MAIN_TABS; i++) {
                int tab_id = k_header_tabs[i];
                const char *tname = tab_label(tab_id);
                float tw = tracked_size(F_NAV, TAB_FS, tname, TAB_TRACK).x + 34.0f;
                bool cur = g_tab == tab_id;
                ImGui::SetCursorScreenPos(P(tx, 0));
                ImGui::PushID(tab_id);
                bool en = !(busy && tab_id == TAB_SETTINGS);
                ImGui::BeginDisabled(!en);
                if (ui_invisible_button("##tab", S(tw, HDR_H), ImGuiButtonFlags_EnableNav)) {
                    g_tab = tab_id;
                    if (tab_id != TAB_PLAY && !mp4_running) g_mp4_compile_view = false, g_mp4_compile_complete = false;
                }
                ImGui::EndDisabled();
                bool hot = en && item_hot();
                bool nav_foc = en && item_nav_focused();
                if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::PopID();
                if (cur) {
                    dl->AddRectFilledMultiColor(P(tx, HDR_H * 0.25f), P(tx + tw, HDR_H),
                                                IM_COL32(177, 74, 242, 0), IM_COL32(177, 74, 242, 0),
                                                IM_COL32(177, 74, 242, 30), IM_COL32(177, 74, 242, 30));
                    dl->AddRectFilledMultiColor(P(tx, HDR_H - 2.5f), P(tx + tw, HDR_H),
                                                IM_COL32(200, 44, 76, 255), C_TEAL, C_TEAL, IM_COL32(200, 44, 76, 255));
                } else if (hot) {
                    dl->AddRectFilled(P(tx + 8, HDR_H - 2.0f), P(tx + tw - 8, HDR_H), IM_COL32(160, 108, 200, 140));
                }
                if (nav_foc)
                    dl->AddRect(P(tx + 3, 6), P(tx + tw - 3, HDR_H - 6), C_FOCUS, 4.0f * g_s, 0, 2.0f * g_s);
                float th = text_size(F_NAV, TAB_FS, "A").y;
                tracked(dl, F_NAV, TAB_FS, tx + 17.0f, (HDR_H - th) * 0.5f,
                        cur ? C_INK : !en ? IM_COL32(168, 156, 183, 96) : hot ? C_TEXT : IM_COL32(181, 170, 189, 255),
                        tname, TAB_TRACK);
                tx += tw + 8.0f;
            }
            // Dedicated top-right DIAGNOSTICS header entry (UX-3: blends with idle header tabs; normal hover/active/focus contrast)
            if (show_diag_hdr) {
                float px0 = right_edge - diag_w;
                bool cur_d = (g_tab == TAB_DIAGNOSTICS);
                ImGui::SetCursorScreenPos(P(px0, 0));
                if (ui_invisible_button("##hdr_diag", S(diag_w, HDR_H), ImGuiButtonFlags_EnableNav)) {
                    g_tab = TAB_DIAGNOSTICS;
                    if (!mp4_running) g_mp4_compile_view = false, g_mp4_compile_complete = false;
                }
                bool hot_d = item_hot();
                bool nav_d = item_nav_focused();
                if (hot_d && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (cur_d) {
                    dl->AddRectFilledMultiColor(P(px0, HDR_H * 0.25f), P(px0 + diag_w, HDR_H),
                                                IM_COL32(177, 74, 242, 0), IM_COL32(177, 74, 242, 0),
                                                IM_COL32(177, 74, 242, 30), IM_COL32(177, 74, 242, 30));
                    dl->AddRectFilledMultiColor(P(px0, HDR_H - 2.5f), P(px0 + diag_w, HDR_H),
                                                IM_COL32(200, 44, 76, 255), C_TEAL, C_TEAL, IM_COL32(200, 44, 76, 255));
                } else if (hot_d) {
                    dl->AddRectFilled(P(px0 + 8, HDR_H - 2.0f), P(px0 + diag_w - 8, HDR_H), IM_COL32(160, 108, 200, 140));
                }
                if (nav_d)
                    dl->AddRect(P(px0 + 3, 6), P(px0 + diag_w - 3, HDR_H - 6), C_FOCUS, 4.0f * g_s, 0, 2.0f * g_s);
                float pt_h = text_size(F_NAV, 10.5f, "A").y;
                tracked(dl, F_NAV, 10.5f, px0 + 12.0f, (HDR_H - pt_h) * 0.5f,
                        cur_d ? C_INK : hot_d ? C_TEXT : IM_COL32(181, 170, 189, 255), diag_t, 1.2f);
            }
            // L1 / R1 (Q / E) change visible pages (except Settings, where they switch the 4 settings groups)
            int cap_dev;
            bind_capture_active(&cap_dev, NULL, NULL);
            if (!typing && !popup && cap_dev < 0 && !(busy && g_tab == TAB_PLAY)) {
                int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_E, false)) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_Q, false)) ? -1 : 0;
                if (g_tab == TAB_SETTINGS) step = 0;
                if (step) {
                    const int n_vis = (int)(sizeof k_cycle_tabs / sizeof k_cycle_tabs[0]);
                    int cur_idx = 0;
                    for (int i = 0; i < n_vis; i++) if (k_cycle_tabs[i] == g_tab) { cur_idx = i; break; }
                    for (int tries = 0; tries < n_vis; tries++) {
                        cur_idx = (cur_idx + step + n_vis) % n_vis;
                        int cand = k_cycle_tabs[cur_idx];
                        if (busy && cand == TAB_SETTINGS) continue;
                        g_tab = cand;
                        break;
                    }
                    if (g_tab != TAB_PLAY && !mp4_running) g_mp4_compile_view = false, g_mp4_compile_complete = false;
                }
            }
            if (g_tab != prev_tab) {
                bind_capture_cancel();
                settings_save();
                if (g_tab == TAB_PLAY) g_focus_play = true;
            }
            bool back_key = !typing && !popup && cap_dev < 0 &&
                            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                             ImGui::IsKeyPressed(ImGuiKey_Escape, false));

            bool ready = status.empty();
            std::string picked_folder;
#ifdef _WIN32
            pthread_mutex_lock(&g_mp4_pick_lock);
            picked_folder = g_mp4_selected_folder;
            pthread_mutex_unlock(&g_mp4_pick_lock);
#endif
            Status bar = ready && !g_changing_folder
                ? Status{C_GREEN, "Ready to play  \xc2\xb7  v" + game_version(g_root)}
                : mp4_running ? Status{C_TEAL, std::string("Preparing  \xc2\xb7  ") + mp4_stage_name(g_mp4_stage)}
                : mp4_blocked ? Status{C_RED, "Preparation stopped  \xc2\xb7  see View logs"}
                : Status{C_TEAL, picked_folder.empty() ? "Select your game folder to begin" : "Game folder selected  \xc2\xb7  ready to prepare"};

            // ================= Play (Hero or Morph Ball preparation view)
            if (g_tab == TAB_PLAY) {
                if (show_compile) {
                    bool want_cont = false, want_retry = false, want_logs = false, want_back = false;
                    draw_morphball_compile(dl, HDR_H, H_ - FTR_H, mp4_running, mp4_complete, mp4_blocked,
                                           want_cont, want_retry, want_logs, want_back);
                    if (want_cont) {
                        g_mp4_compile_view = false;
                        g_mp4_compile_complete = false;
                        g_mp4_test_complete = false;
                        g_focus_play = true;
                    }
                    if (want_retry) {
#ifdef _WIN32
                        if (mp4_start_experiment(g_mp4_mode)) {
                            g_mp4_compile_view = true;
                            g_mp4_compile_complete = false;
                        }
#endif
                    }
                    if (want_logs) {
                        g_tab = TAB_DIAGNOSTICS;
                    }
                    if (want_back || (back_key && !mp4_running)) {
                        g_mp4_compile_view = false;
                        g_mp4_compile_complete = false;
                        g_mp4_test_compile = false;
                        g_mp4_test_complete = false;
                    }
                } else {
                    // Prototype v0.3 Play hero column: left-aligned, vertically centered between header & footer
                    float x = 56.0f, cw = fminf(436.0f, W_ - 112.0f);
                    float content_h = 432.0f;
                    float y = HDR_H + fmaxf(28.0f, (H_ - HDR_H - FTR_H - content_h) * 0.46f);

                    y += draw_kicker(dl, x, y, "NATIVE PC RECOMPILATION", true) + 14.0f;
                    y += text(dl, F_H1, 46, x, y, C_TEXT, "METROID").y - 4.0f;
                    y += text(dl, F_H1, 46, x, y, C_TEXT, "PRIME 4").y + 4.0f;
                    y += tracked(dl, F_H2, 24, x + 1, y, IM_COL32(198, 163, 235, 255), "BEYOND", 3.6f).y + 14.0f;
                    y += text(dl, F_BODY, 14.5f, x, y, C_SOFT, "Your game. Recompiled for PC.", cw).y + 24.0f;

                    // Game Installation card (matte panel + crimson left border #c14670)
                    bool play_ready = ready && !g_changing_folder;
#ifdef _WIN32
                    bool pf_checking = !legacy_setup && !picked_folder.empty() && (g_mp4_pf_proc != NULL);
                    bool pf_failed = !legacy_setup && !picked_folder.empty() && g_mp4_pf_done && !g_mp4_pf_ok;
                    bool pf_passed = !legacy_setup && !picked_folder.empty() && g_mp4_pf_done && g_mp4_pf_ok;
                    bool read_only_install = !legacy_setup && !g_mp4_writable;
                    bool can_resume = !legacy_setup && !play_ready && picked_folder.empty() && g_mp4_has_resume;
                    bool can_repair_card = !legacy_setup && !play_ready && picked_folder.empty() && !can_resume && g_mp4_has_staged_game;
#else
                    bool pf_checking = false, pf_failed = false, pf_passed = false, read_only_install = false;
                    bool can_resume = false, can_repair_card = false;
#endif
                    if (!g_save_scanned) saves_scan();
                    bool card_err = !play_ready && (mp4_blocked || pf_failed || read_only_install);
                    std::string status_line = play_ready ? "Ready to play"
                        : read_only_install ? "Install folder is read-only"
                        : pf_checking ? "Checking game folder..."
                        : pf_failed ? "Selected folder cannot be used"
                        : mp4_blocked ? "Preparation stopped"
                        : can_resume ? "Previous preparation did not finish"
                        : can_repair_card ? "Game library needs repair"
                        : !picked_folder.empty() ? "Game folder selected"
                        : "Select your game folder to begin";
                    ImU32 dot_col = play_ready ? C_GREEN : card_err ? C_RED : IM_COL32(168, 108, 232, 255);

                    std::string note_line;
                    if (play_ready) {
                        note_line = "Verified installation  \xc2\xb7  v" + game_version(g_root);
                        if (g_save_time) note_line += "  \xc2\xb7  Save " + fmt_time(g_save_time);
                    } else if (read_only_install) {
                        note_line = mp4_failure_text("INSTALL_NOT_WRITABLE");
                    } else if (pf_checking) {
                        note_line = "Inspecting " + shorten_path(picked_folder, 50) + "...";
                    } else if (pf_failed) {
#ifdef _WIN32
                        note_line = mp4_failure_text(g_mp4_pf_cat);
                        if (!strcmp(g_mp4_pf_cat, "LOW_SPACE") && g_mp4_pf_need_gb > 0.1) {
                            char sp[96];
                            snprintf(sp, sizeof sp, " (%.1f GB free, %.1f GB needed.)", g_mp4_pf_free_gb, g_mp4_pf_need_gb);
                            note_line += sp;
                        }
#endif
                    } else if (mp4_blocked) {
                        note_line = g_mp4_job_state;
                    } else if (can_resume) {
                        note_line = "Verified progress from your earlier run is saved. Press Resume to continue where it stopped.";
                    } else if (can_repair_card) {
                        note_line = "Verified game files are already installed, but the compiled game library is missing or mismatched.";
                    } else if (pf_passed) {
#ifdef _WIN32
                        note_line = std::string(mp4_preflight_ready_label()) + "\n" + shorten_path(picked_folder, 56);
#endif
                    } else if (!picked_folder.empty()) {
                        note_line = "Folder: " + shorten_path(picked_folder, 54);
                    } else {
                        note_line = legacy_setup ? "Choose the development game folder."
                                : "Choose the folder with your Switch 1 game + 1.1.0 update (.xci / .nsp + prod.keys) or extracted 1.1.0 files.";
                    }
                    bool module_restart = false;
#ifdef _WIN32
                    if (play_ready) {  // the module chosen before Prepare: on its way, not added, or waiting for a restart
                        char module_line[480];
                        dlaa_auto_text(module_line, sizeof module_line);
                        if (*module_line) note_line += std::string("\n") + module_line;
                        module_restart = *module_line && dlaa_restart_needed();
                    }
                    bool show_discard = !legacy_setup && g_mp4_has_resume && !mp4_running;
#else
                    bool show_discard = false;
#endif
                    float note_h = text_size(F_SMALL, 11.5f, note_line.c_str(), cw - 40.0f).y;
                    float extra_row_h = (play_ready || (g_changing_folder && ready) || mp4_blocked || show_discard) ? 36.0f : 0.0f;
                    float card_h = 128.0f + note_h + extra_row_h;
#ifdef _WIN32
                    if (module_offer && !play_ready) card_h += DLAA_SETUP_H;
#endif
                    panel_uix(dl, x, y, cw, card_h, true, 9.0f);

                    float ix = x + 20.0f, iy = y + 18.0f, iw = cw - 40.0f;
                    iy += tracked(dl, F_NAV, 10.0f, ix, iy, IM_COL32(185, 163, 207, 255), "GAME INSTALLATION", 1.6f).y + 12.0f;

                    // Status dot with soft glow + status label
                    float dot_y = iy + text_size(F_BODY, 14, "A").y * 0.5f;
                    dl->AddCircleFilled(P(ix + 4.5f, dot_y), 8.0f * g_s, (dot_col & 0x00FFFFFF) | 0x38000000, 24);
                    dl->AddCircleFilled(P(ix + 4.5f, dot_y), 4.0f * g_s, dot_col, 24);
                    iy += text(dl, F_BODY, 14, ix + 16.0f, iy, card_err ? C_RED : C_TEXT, status_line.c_str()).y + 15.0f;

                    // Action buttons row
                    float btn_h = 42.0f, gap = 10.0f;
                    const char *folder_lbl = (play_ready || !picked_folder.empty() || can_resume || can_repair_card) ? "Change folder" : "Select folder";
                    float fw = fmaxf(138.0f, text_size(F_LABEL, 14, folder_lbl).x + 30.0f);
                    if (button("##play_folder", folder_lbl, ix, iy, fw, btn_h, BTN_SECONDARY, !mp4_running)) {
                        SDL_ShowOpenFolderDialog(mp4_picked_folder, NULL, win, NULL, false);
                    }
                    float px = ix + fw + gap, pw = iw - fw - gap;
                    if (play_ready) {
                        bool pressed = button("##play", "PLAY", px, iy, pw, btn_h, BTN_PRIMARY, true, IC_PLAY, F_BTN, 15, g_focus_play);
                        if (g_focus_play) ImGui::SetKeyboardFocusHere(-1), g_focus_play = false;
                        if (g_play_pending) pressed = true, g_play_pending = false;
                        if (pressed) {
                            // MP4 is fixed 16:9 (widescreen.c is Link's Awakening only): skip the LA aspect prompt
                            if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                            else play = true;
                        }
                    } else {
                        const char *act_lbl = can_resume ? "RESUME" : can_repair_card ? "REPAIR" : "PREPARE";
                        const char *act_mode = can_repair_card ? "repair" : "prepare";
                        bool can_prepare = !read_only_install && !pf_checking && !pf_failed &&
                                           (!picked_folder.empty() || ready || can_resume || can_repair_card);
                        if (button("##mp4_prepare", act_lbl, px, iy, pw, btn_h, BTN_PRIMARY, can_prepare && !mp4_running && !module_busy,
                                   IC_NONE, F_BTN, 14.5f)) {
#ifdef _WIN32
                            if (mp4_start_experiment(act_mode)) {
                                g_mp4_compile_view = true;
                                g_mp4_compile_complete = false;
                            }
#endif
                        }
                    }
                    iy += btn_h + 12.0f;
                    iy += text(dl, F_SMALL, 11.5f, ix, iy, card_err ? C_RED : C_MUTED, note_line.c_str(), iw).y + 10.0f;

                    // Optional secondary utility row inside card (Add to Steam when ready, Cancel when changing folder, Discard staging, View logs on error)
                    if (play_ready) {
#ifdef _WIN32
                        if (button("##steam_add", "Add to Steam", ix, iy, 0, 30, BTN_SECONDARY, true, IC_NONE, F_LABEL, 12.0f)) {
                            poll_steam_registration();
                            if (g_steam_state != 1) g_steam_state = 0;
                            ImGui::OpenPopup("##steam_register_confirm");
                        }
                        if (module_restart && button("##dlaa_restart", "Restart for DLAA", ix + 140.0f, iy, 0, 30, BTN_SECONDARY, true, IC_NONE, F_LABEL, 12.0f))
                            dlaa_restart();
                        else if (show_discard && button("##discard_staging", "Discard incomplete rebuild", ix + 140.0f, iy, 0, 30, BTN_GHOST, true, IC_NONE, F_LABEL, 12.0f))
                            mp4_run_discard_sync();
#endif
                    } else if (g_changing_folder && ready) {
                        if (button("##cancel_chg", "Keep current installation", ix, iy, 0, 30, BTN_GHOST, true, IC_NONE, F_LABEL, 12.0f)) {
                            g_changing_folder = false;
#ifdef _WIN32
                            mp4_preflight_reset();
                            pthread_mutex_lock(&g_mp4_pick_lock);  // (AUD01-017: the folder picked then is forgotten too)
                            g_mp4_selected_folder.clear();
                            pthread_mutex_unlock(&g_mp4_pick_lock);
#endif
                        }
                    } else if (show_discard) {
#ifdef _WIN32
                        if (button("##discard_staging", "Discard incomplete files", ix, iy, 0, 30, BTN_GHOST, true, IC_NONE, F_LABEL, 12.0f)) {
                            mp4_run_discard_sync();
                            g_mp4_stage = "SELECTING_FILES";
                            g_mp4_category = "NONE";
                            status = check_game_files(g_root);
                        }
                        if (mp4_blocked && button("##play_err_logs", "View logs", ix + 205.0f, iy, 0, 30, BTN_GHOST, true, IC_EXTERNAL, F_LABEL, 12.0f)) {
                            g_tab = TAB_DIAGNOSTICS;
                        }
#endif
                    } else if (mp4_blocked) {
                        if (button("##play_err_logs", "View logs", ix, iy, 0, 30, BTN_GHOST, true, IC_EXTERNAL, F_LABEL, 12.0f)) {
                            g_tab = TAB_DIAGNOSTICS;
                        }
                    }
#ifdef _WIN32
                    if (module_offer && !play_ready) dlaa_setup_draw(dl, ix, iy + (extra_row_h > 0 ? 40.0f : 4.0f), iw, s, !mp4_running);
#endif

#ifdef _WIN32
                    if (begin_question("##steam_register_confirm", s)) {
                        poll_steam_registration();
                        ImGui::PushTextWrapPos(540 * s);
                        popup_heading("Add MP4ReCOMP to Steam");
                        if (g_steam_state == 0) {
                            ImGui::TextWrapped("Steam must close to add a library shortcut safely. The launcher will "
                                               "save a backup of Steam's shortcut file, register this MP4ReCOMP "
                                               "installation, then restart Steam. Your game files and saves will not be touched.");
                        } else if (g_steam_state == 1) {
                            ImGui::TextWrapped("Closing Steam, registering the shortcut, and restarting Steam... "
                                               "Please keep MP4ReCOMP open until this finishes.");
                        } else {
                            ImGui::TextWrapped("%s", g_steam_registration_message.c_str());
                        }
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0, 14 * s));
                        if (g_steam_state == 0) {
                            if (popup_primary_button("Add and restart Steam", ImVec2(244 * s, 40 * s)))
                                start_steam_registration();
                            ImGui::SameLine();
                            if (ImGui::Button("Cancel", ImVec2(120 * s, 40 * s)))
                                ImGui::CloseCurrentPopup();
                        } else if (g_steam_state == 1) {
                            ImGui::TextDisabled("Working...");
                        } else {
                            if (g_steam_state == 4 && popup_primary_button("Retry", ImVec2(140 * s, 40 * s)))
                                start_steam_registration();
                            if (g_steam_state == 4) ImGui::SameLine();
                            if (ImGui::Button("Done", ImVec2(140 * s, 40 * s))) {
                                g_steam_state = 0;
                                ImGui::CloseCurrentPopup();
                            }
                        }
                        end_question();
                    }
#endif
                    if (g_tip_test) ImGui::OpenPopup(g_settings.aspect_asked ? "##menutip" : "##aspect"), g_tip_test = false;
                    if (aspect_prompt(s)) {
                        if (g_settings.menu_tip_seen) play = true;
                        else ImGui::OpenPopup("##menutip");
                    }
                    if (menu_tip(s)) play = true;
                }
            }

            // ================= Saves (UIX 2.0: deliberate unavailable state; existing saves untouched)
            if (g_tab == TAB_SAVES) {
                float pw = fminf(1040.0f, W_ - 88.0f), px = (W_ - pw) * 0.5f, py = HDR_H + 34.0f;
                py += page_title(dl, px, py, "LOCAL STORAGE", "Saves", "A dedicated space for your game progress.") + 24.0f;
                float eh = fmaxf(250.0f, H_ - FTR_H - py - 36.0f);
                panel_uix(dl, px, py, pw, eh, false, 9.0f);
                float cy = py + eh * 0.5f - 46.0f;
                const char *h3 = "Save management unavailable";
                ImVec2 hs = text_size(F_H2, 21, h3);
                text(dl, F_H2, 21, px + (pw - hs.x) * 0.5f, cy, C_TEXT, h3);
                const char *l1 = "The current launcher keeps this feature disabled until MP4-specific save paths are validated.";
                const char *l2 = "Existing game saves on this PC are preserved untouched.";
                ImVec2 s1 = text_size(F_BODY, 14, l1), s2 = text_size(F_BODY, 14, l2);
                text(dl, F_BODY, 14, px + (pw - s1.x) * 0.5f, cy + hs.y + 14.0f, C_SOFT, l1);
                text(dl, F_BODY, 14, px + (pw - s2.x) * 0.5f, cy + hs.y + 38.0f, C_MUTED, l2);
                bar = {C_TEAL, "Save management unavailable  \xc2\xb7  existing local saves are preserved"};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Settings (UIX 2.0: 190px left sidebar — Game / Controls / Audio / Video; Diagnostics promoted to header)
            if (g_tab == TAB_SETTINGS) {
                const int n_settings_groups = 4;
                if (g_settings_tab < 0 || g_settings_tab >= n_settings_groups) g_settings_tab = 0;

                float pw = fminf(1080.0f, W_ - 80.0f), px = (W_ - pw) * 0.5f, py = HDR_H + 26.0f;
                float hdr_y0 = py;
                py += page_title(dl, px, py, "SYSTEM CONFIGURATION", "Settings", "Fine-tune your game and controls.") + 18.0f;
                // Live Settings feedback toast pill (top-right of Settings header: Applied / Canceled / Restored / Restart needed)
                {
                    char nbuf[256] = "";
                    if (menu_notice_peek(nbuf, sizeof nbuf)) {
                        ImVec2 ns = text_size(F_SMALL, 12.5f, nbuf);
                        float pill_w = ns.x + 36.0f, pill_h = 34.0f;
                        float pill_x = px + pw - pill_w, pill_y = hdr_y0 + 18.0f;
                        bool is_cancel = strstr(nbuf, "canceled") != NULL || strstr(nbuf, "staged") != NULL;
                        bool is_restart = strstr(nbuf, "restart") != NULL;
                        ImU32 dot_c = is_restart ? IM_COL32(236, 178, 86, 255)
                                    : is_cancel  ? IM_COL32(212, 155, 248, 255)
                                                 : C_GREEN;
                        dl->AddRectFilled(P(pill_x, pill_y), P(pill_x + pill_w, pill_y + pill_h), IM_COL32(24, 16, 36, 240), 7.0f * g_s);
                        dl->AddRect(P(pill_x, pill_y), P(pill_x + pill_w, pill_y + pill_h), IM_COL32(187, 100, 255, 185), 7.0f * g_s, 0, 1.2f * g_s);
                        dl->AddCircleFilled(P(pill_x + 14.0f, pill_y + pill_h * 0.5f), 4.0f * g_s, dot_c, 16);
                        text(dl, F_SMALL, 12.5f, pill_x + 25.0f, pill_y + (pill_h - ns.y) * 0.5f, C_TEXT, nbuf);
                    }
                }
                float body_h = H_ - FTR_H - py - 20.0f;
                float side_w = 190.0f, gap = 18.0f;
                float right_x = px + side_w + gap, right_w = pw - side_w - gap;

                // L1/R1 (or Q/E) cycle through visible settings groups
                if (!typing && !popup && cap_dev < 0) {
                    int sstep = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                              : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
                    if (sstep) {
                        bind_capture_cancel();
                        settings_save();
                        g_settings_tab = (g_settings_tab + sstep + n_settings_groups) % n_settings_groups;
                        g_settings_focus_body = true;
                    }
                }

                // Left sidebar panel (4 active groups: Game / Controls / Audio / Video)
                static const char *const st_groups[4] = {"Game", "Controls", "Audio", "Video"};
                float side_h = n_settings_groups * 46.0f + (n_settings_groups - 1) * 6.0f + 28.0f;
                panel_uix(dl, px, py, side_w, side_h, false, 9.0f);
                for (int i = 0; i < n_settings_groups; ++i) {
                    float bx = px + 14.0f, by = py + 14.0f + i * 52.0f, bw = side_w - 28.0f, bh = 44.0f;
                    bool cur = (g_settings_tab == i);
                    ImGui::SetCursorScreenPos(P(bx, by));
                    ImGui::PushID(100 + i);
                    if (ui_invisible_button("##sgroup", S(bw, bh), ImGuiButtonFlags_EnableNav)) {
                        if (g_settings_tab != i) {
                            bind_capture_cancel();
                            settings_save();
                            g_settings_tab = i;
                            g_settings_focus_body = true;
                        }
                    }
                    bool hot = item_hot();
                    bool nav_foc = item_nav_focused();
                    if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::PopID();
                    if (cur) {
                        dl->AddRectFilled(P(bx, by), P(bx + bw, by + bh), IM_COL32(113, 54, 165, 58), 5.0f * g_s);
                        dl->AddRect(P(bx, by), P(bx + bw, by + bh), IM_COL32(160, 91, 216, 128), 5.0f * g_s, 0, 1.0f * g_s);
                        dl->AddRectFilled(P(bx, by + 3), P(bx + 3.0f, by + bh - 3), IM_COL32(184, 106, 250, 255));
                    } else if (hot) {
                        dl->AddRectFilled(P(bx, by), P(bx + bw, by + bh), IM_COL32(113, 54, 165, 28), 5.0f * g_s);
                    }
                    if (nav_foc)
                        dl->AddRect(P(bx - 3, by - 3), P(bx + bw + 3, by + bh + 3), C_FOCUS, 7.0f * g_s, 0, 2.0f * g_s);
                    float lh = text_size(F_LABEL, 14, st_groups[i]).y;
                    text(dl, F_LABEL, 14, bx + 15.0f, by + (bh - lh) * 0.5f, cur ? C_INK : hot ? C_TEXT : IM_COL32(186, 174, 201, 255),
                         st_groups[i]);
                }

                // Right settings body panel
                panel_uix(dl, right_x, py, right_w, body_h, false, 9.0f);
                float sc = ds.y / 1080.0f;
                ImGui::SetCursorScreenPos(P(right_x + 2, py + 2));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22 * g_s, 18 * g_s));
                ImGui::BeginChild("##settings_body", S(right_w - 4, body_h - 4), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);

                if (g_settings_tab == 0) {
                    // ---- Game: shared folder, detected version, prep status, rebuild with confirm, game language, Switch fonts
                    ImGui::PushFont(g_font_menu);
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Game");
                    ImGui::PopFont();
                    ImGui::Spacing();
                    ImDrawList *cdl = ImGui::GetWindowDrawList();
                    auto setting_divider = [&]() {
                        ImVec2 cur = ImGui::GetCursorScreenPos();
                        cdl->AddLine(cur, ImVec2(cur.x + ImGui::GetContentRegionAvail().x, cur.y), IM_COL32(120, 82, 141, 64), 1.0f);
                        ImGui::Dummy(ImVec2(0, 3 * g_s));
                    };

                    // Row 1: Game folder (shared with Play)
                    setting_divider();
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Game folder");
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 160 * g_s);
                    ImGui::BeginDisabled(mp4_running);
                    if (ImGui::Button(picked_folder.empty() && !ready ? "Select folder" : "Change folder", ImVec2(160 * g_s, 32 * g_s)))
                        SDL_ShowOpenFolderDialog(mp4_picked_folder, NULL, win, NULL, false);
                    ImGui::EndDisabled();
                    std::string folder_show = !picked_folder.empty() ? picked_folder
                                            : ready ? g_root : std::string("Not selected");
                    ImGui::TextDisabled("Same installation used on the Play page: %s", shorten_path(folder_show, 74).c_str());
                    ImGui::Dummy(ImVec2(0, 4 * g_s));

                    // Row 2: Detected game version
                    setting_divider();
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Detected game version");
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 180 * g_s);
                    std::string ver_show = (ready && !g_changing_folder) ? ("Switch 1  v" + game_version(g_root)) : std::string("—");
                    ImGui::TextColored(ImVec4(198.f/255.f, 163.f/255.f, 235.f/255.f, 1.f), "%s", ver_show.c_str());
                    ImGui::TextDisabled("Requires Metroid Prime 4: Beyond Switch 1 with update 1.1.0 applied.");
                    ImGui::Dummy(ImVec2(0, 4 * g_s));

                    // Row 3: Preparation status
                    setting_divider();
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Preparation status");
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 180 * g_s);
                    const char *pstat = (ready && !g_changing_folder) ? "Ready to play"
                                      : mp4_running ? "Preparing..."
                                      : mp4_blocked ? "Stopped (see logs)"
                                      : !picked_folder.empty() ? "Folder selected" : "Not prepared";
                    ImVec4 pcol = (ready && !g_changing_folder) ? ImVec4(101.f/255.f, 216.f/255.f, 171.f/255.f, 1.f)
                                : mp4_blocked ? ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f)
                                : ImVec4(212.f/255.f, 155.f/255.f, 248.f/255.f, 1.f);
                    ImGui::TextColored(pcol, "%s", pstat);
                    ImGui::TextDisabled("Shared live status with the Play page.");
                    ImGui::Dummy(ImVec2(0, 4 * g_s));

                    // Row 4a: Verify & repair installation (standalone installs: checks files & repairs missing/damaged build)
#ifdef _WIN32
                    if (!legacy_setup) {
                        setting_divider();
                        ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Verify & repair installation");
                        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 160 * g_s);
                        bool can_repair_btn = !mp4_running && !module_busy && g_mp4_writable &&
                                              (ready || g_mp4_has_staged_game || !picked_folder.empty());
                        ImGui::BeginDisabled(!can_repair_btn);
                        if (ImGui::Button("Verify / Repair", ImVec2(160 * g_s, 32 * g_s))) {
                            if (mp4_start_experiment("repair")) {
                                g_tab = TAB_PLAY;
                                g_mp4_compile_view = true;
                                g_mp4_compile_complete = false;
                            }
                        }
                        ImGui::EndDisabled();
                        ImGui::TextDisabled("Verifies game data and repairs any missing or damaged build without re-copying 28 GB or touching saves.");
                        ImGui::Dummy(ImVec2(0, 4 * g_s));
                    }
#endif

                    // Row 4b: Rebuild native game (explicit confirmation modal; non-destructive, preserves saves & settings)
                    setting_divider();
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Rebuild native game");
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 160 * g_s);
#ifdef _WIN32
                    bool can_rebuild = !mp4_running && !module_busy && (legacy_setup || g_mp4_writable) &&
                                       (ready || g_mp4_has_staged_game || !picked_folder.empty());
#else
                    bool can_rebuild = !mp4_running && !module_busy && (ready || !picked_folder.empty());
#endif
                    ImGui::BeginDisabled(!can_rebuild);
                    if (ImGui::Button("Rebuild...", ImVec2(160 * g_s, 32 * g_s)))
                        ImGui::OpenPopup("##confirm_rebuild");
                    ImGui::EndDisabled();
                    ImGui::TextDisabled("Recompiles the native game library cleanly. Your working build stays playable if stopped; saves and settings are never deleted.");
                    if (begin_question("##confirm_rebuild", s)) {
                        ImGui::PushTextWrapPos(540 * s);
                        popup_heading("Rebuild native game?");
                        ImGui::TextWrapped("This will recompile the native game library cleanly from your verified "
                                           "game files. Your current working build remains playable if cancelled "
                                           "or interrupted. Your saves, shader cache, and settings will not be deleted.");
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0, 14 * s));
                        if (popup_primary_button("Start rebuild", ImVec2(210 * s, 40 * s))) {
                            ImGui::CloseCurrentPopup();
#ifdef _WIN32
                            if (mp4_start_experiment("rebuild")) {
                                g_tab = TAB_PLAY;
                                g_mp4_compile_view = true;
                                g_mp4_compile_complete = false;
                            }
#endif
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("Cancel", ImVec2(120 * s, 40 * s)) ||
                            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        end_question();
                    }
                    ImGui::Dummy(ImVec2(0, 4 * g_s));

                    // Row 4c: Local updates & rollback (standalone installs only)
#ifdef _WIN32
                    if (!legacy_setup) mp4_upd_settings_draw(g_s, s, mp4_running, module_busy);
#endif
                    ImGui::Dummy(ImVec2(0, 4 * g_s));

                    // Row 5: Game text language (existing native setting preserved)
                    setting_divider();
                    {
                        char autol[64];
                        snprintf(autol, sizeof autol, "Auto (%s)", settings_language_name());
                        const char *names[N_LANGUAGES];
                        names[0] = autol;
                        for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
                        ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Game text language");
                        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 220 * g_s);
                        ImGui::SetNextItemWidth(220 * g_s);
                        if (ImGui::Combo("##game_lang", &g_settings.language, names, N_LANGUAGES)) {
                            settings_save();
                            menu_notice("Game language saved — applies on next launch", 4);
                        }
                        ImGui::TextDisabled("System language reported to the game on next start.");
                    }
                    ImGui::Dummy(ImVec2(0, 4 * g_s));

                    // Row 6: Optional Switch game fonts (preserved from retired Files tab)
                    setting_divider();
                    import_fonts();
                    bool fs = have_font(FONT_STD, 4), fe = have_font(FONT_EXT, 2);
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "In-game Switch fonts");
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x - (fs || fe ? 330 : 160) * g_s);
                    static const SDL_DialogFileFilter font_f[] = {{"Switch fonts", "bfttf;ttf"}};
                    if (ImGui::Button("Import fonts...", ImVec2(160 * g_s, 32 * g_s)))
                        SDL_ShowOpenFileDialog(picked_fonts, NULL, g_launcher_win, font_f, 1, NULL, true);
                    if (fs || fe) {
                        ImGui::SameLine();
                        if (ImGui::Button("Use substitute", ImVec2(160 * g_s, 32 * g_s))) {
                            remove_fonts();
                            menu_notice("Restored substitute fonts", 3);
                        }
                    }
                    ImGui::TextDisabled("Text: %s   |   Button icons: %s",
                                        fs ? "Nintendo font (imported)" : "Substitute",
                                        fe ? "Imported" : "Substitute");
                    if (!g_font_msg.empty()) ImGui::TextWrapped("%s", g_font_msg.c_str());

                    // Row 7: Restore game settings to defaults
                    ImGui::Dummy(ImVec2(0, 4 * g_s));
                    setting_divider();
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Restore game defaults");
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 160 * g_s);
                    ImGui::BeginDisabled(g_settings.language == 0);
                    if (ImGui::Button("Restore defaults", ImVec2(160 * g_s, 32 * g_s))) {
                        g_settings.language = 0;
                        settings_save();
                        menu_notice("Game settings restored to defaults", 4);
                    }
                    ImGui::EndDisabled();
                    ImGui::TextDisabled("Resets Game text language back to Auto without touching your folder or saves.");
                } else if (g_settings_tab == 1) {
                    ImGui::PushFont(g_font_menu);
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Controls");
                    ImGui::PopFont();
                    ImGui::Spacing();
                    menu_draw_single_section(2, sc, g_font_small, g_font_menu, g_settings_focus_body);
                } else if (g_settings_tab == 2) {
                    ImGui::PushFont(g_font_menu);
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Audio");
                    ImGui::PopFont();
                    ImGui::Spacing();
                    menu_draw_single_section(1, sc, g_font_small, g_font_menu, g_settings_focus_body);
                } else {
                    ImGui::PushFont(g_font_menu);
                    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Video");
                    ImGui::PopFont();
                    ImGui::Spacing();
                    menu_draw_single_section(0, sc, g_font_small, g_font_menu, g_settings_focus_body);
#ifdef _WIN32
                    dlaa_ui_draw(g_s, s, mp4_running);
#endif
                }
                g_settings_focus_body = false;

                ImGui::PopFont();
                ImGui::EndChild();
                bar = {C_TEAL, "Settings are saved automatically  \xc2\xb7  in game: F1"};
                if (back_key && !controls_ui_took_back() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                    bind_capture_cancel();
                    settings_save();
                    g_tab = TAB_PLAY, g_focus_play = true;
                }
            }

            // ================= About (UIX 2.0: version information, Credits & upstream attribution, GitHub)
            if (g_tab == TAB_ABOUT) {
                float pw = fminf(1040.0f, W_ - 88.0f), px = (W_ - pw) * 0.5f, py = HDR_H + 30.0f;
                py += page_title(dl, px, py, "PROJECT INFORMATION", "About MP4ReCOMP",
                                 "A native Windows static recompilation project for Metroid Prime 4: Beyond (Switch 1, v1.1.0).") + 20.0f;

                // Panel 1: Version information
                float p1h = 136.0f;
                panel_uix(dl, px, py, pw, p1h, false, 9.0f);
                float ix = px + 22.0f, iy = py + 18.0f, iw = pw - 44.0f;
                iy += tracked(dl, F_NAV, 10.0f, ix, iy, IM_COL32(185, 163, 207, 255), "VERSION INFORMATION", 1.6f).y + 10.0f;
                float vw = text(dl, F_H2, 22, ix, iy, C_TEXT, "MP4ReCOMP ").x;
                iy += text(dl, F_H2, 22, ix + vw, iy, IM_COL32(201, 161, 239, 255), rt_version()).y + 8.0f;
                text(dl, F_BODY, 13.0f, ix, iy, C_SOFT,
                     "Unofficial Windows static recompilation. No game files, assets, or keys are included. "
                     "Built on LAS Recomp and PKZAReCOMP / ZA Recomp foundations with MIT & third-party attribution retained in source. Not affiliated with Nintendo.", iw);
                py += p1h + 16.0f;

                // Panel 2: Credits (log controls relocated to Settings -> Diagnostics)
                float p2h = 194.0f;
                panel_uix(dl, px, py, pw, p2h, false, 9.0f);
                ix = px + 22.0f, iy = py + 18.0f;
                iy += tracked(dl, F_NAV, 10.0f, ix, iy, IM_COL32(185, 163, 207, 255), "CREDITS", 1.6f).y + 12.0f;

                // Row 1: Upstream foundations & credits
                dl->AddLine(P(ix, iy), P(ix + iw, iy), IM_COL32(120, 82, 141, 64), 1.0f * g_s);
                iy += 12.0f;
                text(dl, F_LABEL, 14.5f, ix, iy, C_TEXT, "Upstream foundations (LAS Recomp & PKZAReCOMP / ZA Recomp)");
                text(dl, F_SMALL, 11.5f, ix, iy + 22, C_MUTED, "Upstream open-source static recompilation foundations credited here; not the MP4ReCOMP repository.");
                float za_w = 178.0f, las_w = 156.0f;
                if (button("##ref_las", "LAS Recomp", ix + iw - za_w - las_w - 10, iy + 2, las_w, 38, BTN_SECONDARY, true, IC_EXTERNAL))
                    SDL_OpenURL("https://github.com/peiikai/LASRecomp");
                if (button("##ref_za", "PKZAReCOMP / ZA", ix + iw - za_w, iy + 2, za_w, 38, BTN_SECONDARY, true, IC_EXTERNAL))
                    SDL_OpenURL("https://github.com/Hexveil404/PokeZ-ARecomp");
                iy += 54.0f;

                // Row 2: Project GitHub
                dl->AddLine(P(ix, iy), P(ix + iw, iy), IM_COL32(120, 82, 141, 64), 1.0f * g_s);
                iy += 12.0f;
                text(dl, F_LABEL, 14.5f, ix, iy, C_TEXT, "MP4ReCOMP GitHub");
                text(dl, F_SMALL, 11.5f, ix, iy + 22, C_MUTED, "Source code, releases and bug reports.");
                if (button("##about_gh", "Open GitHub", ix + iw - 156.0f, iy + 2, 156.0f, 38, BTN_SECONDARY, true, IC_EXTERNAL))
                    SDL_OpenURL(MP4_REPO_URL);

                bar = {C_TEAL, std::string("MP4ReCOMP  \xc2\xb7  ") + rt_version()};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Diagnostics (UIX-03: dedicated header page retaining DIAG-01/02 backend)
            if (g_tab == TAB_DIAGNOSTICS) {
                float pw = fminf(1080.0f, W_ - 80.0f), px = (W_ - pw) * 0.5f, py = HDR_H + 26.0f;
                py += page_title(dl, px, py, "SYSTEM & LOGS", "Diagnostics",
                                 "Review local system info, launcher/gameplay logs, and sanitized diagnostic snapshots.") + 18.0f;
                float body_h = H_ - FTR_H - py - 20.0f;
                panel_uix(dl, px, py, pw, body_h, false, 9.0f);
                ImGui::SetCursorScreenPos(P(px + 2, py + 2));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22 * g_s, 18 * g_s));
                ImGui::BeginChild("##diag_body", S(pw - 4, body_h - 4), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                mp4_diag_ui_draw(g_s, win, g_font_menu, g_font_small);
                ImGui::PopFont();
                ImGui::EndChild();
                bar = {C_TEAL, "Local diagnostics only  \xc2\xb7  review before sharing"};
                if (back_key && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
                    g_tab = TAB_PLAY, g_focus_play = true;
            }

            // Track Diagnostics enter/leave edges across all tabs & routes
            {
                bool on_diag = (g_tab == TAB_DIAGNOSTICS);
                if (on_diag && !was_on_diag) mp4_diag_ui_on_open();
                else if (!on_diag && was_on_diag) mp4_diag_ui_cancel_collect();
                was_on_diag = on_diag;
            }

            // ---- bottom footer bar (UIX 2.0: 44 units, #100c17 bg, #3f294b top border, status left, version + VIEW LOGS right)
            dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(P(0, H_ - FTR_H), P(W_, H_), C_FOOTER);
            dl->AddLine(P(0, H_ - FTR_H), P(W_, H_ - FTR_H), C_FOOTER_LINE, 1.0f * g_s);
            float fcy = H_ - FTR_H * 0.5f;
            dl->AddCircleFilled(P(28, fcy), 6.0f * g_s, (bar.dot & 0x00FFFFFF) | 0x36000000, 20);
            dl->AddCircleFilled(P(28, fcy), 3.2f * g_s, bar.dot, 20);
            text(dl, F_SMALL, 11.5f, 40, fcy - text_size(F_SMALL, 11.5f, "A").y * 0.5f, IM_COL32(167, 154, 182, 255), bar.text.c_str());
            {
                const char *vl = "VIEW LOGS";
                ImVec2 ls = tracked_size(F_NAV, 10.5f, vl, 1.2f);
                float arrow_sz = 12.0f;
                float vl_w = ls.x + 6.0f + arrow_sz;
                float vx = W_ - 28.0f - vl_w, vy = fcy - ls.y * 0.5f;
                ImGui::SetCursorScreenPos(P(vx - 6, fcy - 14));
                bool on_diag_now = (g_tab == TAB_DIAGNOSTICS);
                if (ui_invisible_button("##viewlogs", S(vl_w + 12, 28), ImGuiButtonFlags_EnableNav) && !on_diag_now) {
                    bind_capture_cancel();
                    settings_save();
                    g_tab = TAB_DIAGNOSTICS;
                }
                bool hot_l = item_hot();
                bool nav_l = item_nav_focused();
                if (hot_l && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImU32 vcol = (hot_l || on_diag_now) ? C_INK : IM_COL32(204, 160, 249, 255);
                tracked(dl, F_NAV, 10.5f, vx, vy, vcol, vl, 1.2f);
                icon(dl, IC_EXTERNAL, vx + ls.x + 6.0f + arrow_sz * 0.5f, fcy, arrow_sz, vcol);
                if (hot_l) dl->AddLine(P(vx, vy + ls.y + 2), P(vx + vl_w, vy + ls.y + 2), vcol, 1.0f * g_s);
                if (nav_l) dl->AddRect(P(vx - 6, fcy - 14), P(vx + vl_w + 6, fcy + 14), C_FOCUS, 4.0f * g_s, 0, 2.0f * g_s);

                std::string ver_str = std::string("MP4ReCOMP  \xc2\xb7  ") + rt_version();
                ImVec2 vs = text_size(F_SMALL, 11.0f, ver_str.c_str());
                text(dl, F_SMALL, 11.0f, vx - 28.0f - vs.x, fcy - vs.y * 0.5f, IM_COL32(167, 154, 182, 255), ver_str.c_str());
            }
            if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) {
                const char *b = strrchr(f, '/');
                dl->AddText(P(8, HDR_H + 6), IM_COL32(255, 255, 255, 255), b ? b + 1 : f);
            }
#ifdef _WIN32
            if (!legacy_setup) mp4_upd_startup_popups(s, mp4_running);
#endif
            ImGui::End();
            ImGui::PopStyleColor();
            osk_draw(g_font_menu, s * 0.7f);
            typed_before = ui_text_busy();

            ImGui::Render();
            if (ap_frames && --ap_frames == 0) play = true;
#ifdef __APPLE__
            ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
            [enc endEncoding];
            id<MTLTexture> shot = nil;
            if (shot_at && ++frame == shot_at) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:drawable.texture.pixelFormat
                                             width:drawable.texture.width height:drawable.texture.height mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                shot = [dev newTextureWithDescriptor:td];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromTexture:drawable.texture toTexture:shot];
                [bl endEncoding];
            }
            [cb presentDrawable:drawable];
            [cb commit];
            if (shot) {
                [cb waitUntilCompleted];
                save_png(shot, getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png");
                exit(0);
            }
#else
            if (test_shader_prep) {
                menu_render_shader_prep_preview(vk_frame_cmd(), (int)ds.x, (int)ds.y);
                ImGui::SetCurrentContext(ctx);
            } else {
                ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
            }
            bool shot = shot_at && ++frame == shot_at;
            const char *shot_path = getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png";
            if (shot) remove(shot_path);
            vk_frame_end(shot ? shot_path : NULL);
            if (shot) {
                for (long last = -1, i = 0; i < 100; i++) {
                    SDL_Delay(50);
                    struct stat st;
                    long size = stat(shot_path, &st) == 0 ? (long)st.st_size : -1;
                    if (size > 0 && size == last) break;
                    last = size;
                }
                mp4_diag_ui_shutdown();
                exit(0);
            }
#endif
        }
    }
    // play: hand the window to the game (release all launcher-owned textures cleanly before backend shutdown: UI-04)
    mp4_diag_ui_shutdown();
    settings_save();
    launcher_art_reset();
    launcher_pad_release_stick();  // (AUD01-025: the pads stay open - the in-game menu reads every controller's
                                   // events through them - but no direction is left held for the next start screen)
#ifdef __APPLE__
    ImGui_ImplMetal_Shutdown();
#else
    vk_imgui_backend_shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
    g_start_screen = 0;
}
