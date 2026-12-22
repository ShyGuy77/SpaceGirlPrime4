// REL-01C: Settings > Video > "Optional: DLAA" in the start screen. MP4ReCOMP ships nothing of NVIDIA's: when
// the player accepts NVIDIA's licence here, tools/mp4inspect/mp4_dlaa_module.py gets the SDK files from NVIDIA's own
// GitHub (or from a ZIP the player downloaded) and builds the module on this PC. Installed copies only.
// Also offered on the Play page before Prepare: accepting there only writes the receipt, and the module step starts by
// itself when Prepare is READY. Whatever becomes of it, the game can be played.
// Internal linkage and plain C only (included inside launcher.mm): mp4recomp.dll.a must stay byte-identical.
#pragma once
#ifdef _WIN32
#include "menu.h"  // (MENU_REQUEST_DLAA_SETUP)
extern "C" bool mp4_upscale_needs_restart(int setting_mode);
extern "C" bool mp4_upscale_provider_available(int setting_mode, char *reason, size_t cap);

// (both must be what mp4_dlaa_module.py expects: test_mp4_dlaa_module.py compares them)
#define DLAA_SDK_COMMIT "9981c6350dc58c0ce21f024fd65e31e851c31689"
#define DLAA_LICENSE_NAME "NVIDIA RTX SDKs LICENSE"
#define DLAA_LICENSE_URL "https://github.com/NVIDIA/DLSS/blob/" DLAA_SDK_COMMIT "/LICENSE.txt"
#define DLAA_ZIP_URL "https://github.com/NVIDIA/DLSS/archive/" DLAA_SDK_COMMIT ".zip"

static PlatProc g_dlaa_proc;
static HANDLE g_dlaa_lock = INVALID_HANDLE_VALUE;  // (prepare.lock: never at the same time as Prepare)
static uint64_t g_dlaa_poll_ms;
static char g_dlaa_stage[64], g_dlaa_category[64];
static unsigned g_dlaa_done, g_dlaa_total;
static char g_dlaa_zip[4096];   // the ZIP the player picked (g_lock: the file dialog answers on another thread)
static bool g_dlaa_zip_setup;   // (g_lock) ... on the Play page: for after Prepare
static char g_dlaa_setup_zip[4096];  // that ZIP, until Prepare is READY ("": download)
static int g_dlaa_accepted = -1;     // the acceptance receipt is there, for this SDK version (-1: not looked yet)
static bool g_dlaa_setup;       // the dialog was opened on the Play page
static bool g_dlaa_auto;        // the step Prepare's READY started: the Play page tells how it went
static bool g_dlaa_show_row;    // scroll Settings > Video to the row (its progress) once
static bool g_dlaa_test;        // (LARECOMP_LAUNCHER_SHOT=<frame>:settings:3:dlaa, :setup:dlaa - the dialog open)
static bool g_dlaa_test_row;    // (...:dlaarow - scrolled to the row)
static bool g_dlaa_test_lock;   // (...:dlaalock - the choice under Temporal AA selected)
static int g_dlaa_test_view;    // (:complete:dlaa1..3 - after Prepare: 1 at work, 2 failed, 3 installed)

// <install>\<leaf>; false when this isn't an installed copy or the path is too long
static bool dlaa_path(wchar_t *out, size_t cap, const wchar_t *leaf) {
    auto root = mp4_install_path();
    if (root.empty()) return false;
    int n = _snwprintf(out, cap, L"%ls\\%ls", root.c_str(), leaf);
    return n > 0 && (size_t)n < cap;
}
static bool dlaa_utf8(char *out, int cap, const wchar_t *w) {
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL) > 0;
}
static bool dlaa_file(const wchar_t *leaf) {
    wchar_t p[2048];
    if (!dlaa_path(p, 2048, leaf)) return false;
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool dlaa_installed(void) { return dlaa_file(L"mp4_ngx_bridge.dll") && dlaa_file(L"nvngx_dlss.dll"); }

static void dlaa_stop(const char *category) {
    snprintf(g_dlaa_stage, sizeof g_dlaa_stage, "BLOCKED");
    snprintf(g_dlaa_category, sizeof g_dlaa_category, "%s", category);
    if (g_dlaa_lock != INVALID_HANDLE_VALUE) CloseHandle(g_dlaa_lock), g_dlaa_lock = INVALID_HANDLE_VALUE;
    fprintf(stderr, "[launcher] DLAA module: stopped (%s)\n", category);
}

static unsigned dlaa_mb(unsigned kib) { return (unsigned)((uint64_t)kib * 1024 / 1000000); }  // (as the dialog's 63 MB)
static bool dlaa_running(void) { return g_dlaa_proc || g_dlaa_test_view == 1; }
static bool dlaa_failed(void) { return !dlaa_running() && !strcmp(g_dlaa_stage, "BLOCKED"); }

// The acceptance receipt (prepare\\status\\dlaa-acceptance.json) is the player's choice: there = accepted and wanted.
// One for another version of NVIDIA's SDK doesn't count (mp4_dlaa_module.py refuses it too).
static bool dlaa_accepted(void) {
    if (g_dlaa_accepted >= 0) return g_dlaa_accepted;
    g_dlaa_accepted = 0;
    wchar_t p[2048];
    char buf[512];
    if (!dlaa_path(p, 2048, L"prepare\\status\\dlaa-acceptance.json")) return false;
    FILE *f = _wfopen(p, L"rb");
    if (!f) return false;
    buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
    fclose(f);
    g_dlaa_accepted = strstr(buf, "\"accepted\": true") && strstr(buf, "\"license\": \"" DLAA_LICENSE_NAME "\"") &&
                      strstr(buf, "\"sdk_commit\": \"" DLAA_SDK_COMMIT "\"");
    return g_dlaa_accepted;
}
// The player pressed Accept: write that down for the module step
static bool dlaa_accept(void) {
    static wchar_t p[2048];
    if (!dlaa_path(p, 2048, L"prepare\\status")) return dlaa_stop("WORKSPACE_NOT_READY"), false;
    CreateDirectoryW(p, NULL);
    SYSTEMTIME t;
    GetSystemTime(&t);
    g_dlaa_accepted = 0;
    FILE *f = dlaa_path(p, 2048, L"prepare\\status\\dlaa-acceptance.json") ? _wfopen(p, L"wb") : NULL;
    if (!f) return dlaa_stop("INTERNAL_IO_ERROR"), false;
    fprintf(f, "{\"accepted\": true, \"license\": \"" DLAA_LICENSE_NAME "\", \"sdk_commit\": \"" DLAA_SDK_COMMIT "\", "
            "\"accepted_utc\": \"%04d-%02d-%02dT%02d:%02d:%02dZ\"}\n",
            t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    if (fclose(f)) return dlaa_stop("INTERNAL_IO_ERROR"), false;
    g_dlaa_accepted = 1;
    g_dlaa_setup_zip[0] = 0;
    if (dlaa_failed()) g_dlaa_stage[0] = 0;  // (an earlier try's message)
    fprintf(stderr, "[launcher] DLAA module: NVIDIA's licence accepted\n");
    return true;
}
// Switched off again on the Play page: no receipt, so Prepare's READY starts nothing
static void dlaa_withdraw(void) {
    wchar_t p[2048];
    if (dlaa_path(p, 2048, L"prepare\\status\\dlaa-acceptance.json")) DeleteFileW(p);
    g_dlaa_accepted = -1;  // (looked up again: still there if it couldn't be deleted)
    g_dlaa_setup_zip[0] = 0;
    fprintf(stderr, "[launcher] DLAA module: not wanted any more\n");
}

// Run the module step (the receipt is there). zip: "" = download.
static void dlaa_start(const char *zip) {
    static wchar_t dir[2048], status[2048], receipt[2048], python[2048], helper[2048], lock[2048];
    static char root8[6144], status8[6144], receipt8[6144], python8[6144], helper8[6144], log8[6200];
    if (g_dlaa_proc) return;
    g_dlaa_done = g_dlaa_total = 0;
    if (!dlaa_path(dir, 2048, L"prepare\\status") || !dlaa_path(status, 2048, L"prepare\\status\\dlaa-status.txt") ||
        !dlaa_path(receipt, 2048, L"prepare\\status\\dlaa-acceptance.json") ||
        !dlaa_path(lock, 2048, L"prepare\\status\\prepare.lock") ||
        !dlaa_path(python, 2048, L"tools\\python\\python.exe") ||
        !dlaa_path(helper, 2048, L"prepare\\src\\tools\\mp4inspect\\mp4_dlaa_module.py") ||
        !dlaa_utf8(root8, sizeof root8, mp4_install_path().c_str()) || !dlaa_utf8(status8, sizeof status8, status) ||
        !dlaa_utf8(receipt8, sizeof receipt8, receipt) || !dlaa_utf8(python8, sizeof python8, python) ||
        !dlaa_utf8(helper8, sizeof helper8, helper))
        return dlaa_stop("WORKSPACE_NOT_READY");
    CreateDirectoryW(dir, NULL);
    g_dlaa_lock = CreateFileW(lock, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (g_dlaa_lock == INVALID_HANDLE_VALUE)
        return dlaa_stop(GetLastError() == ERROR_SHARING_VIOLATION ? "PREPARE_ALREADY_RUNNING" : "INTERNAL_IO_ERROR");
    if (!DeleteFileW(status) && GetLastError() != ERROR_FILE_NOT_FOUND) return dlaa_stop("INTERNAL_IO_ERROR");
    snprintf(log8, sizeof log8, "%s.log", status8);  // (a Python error before the step's own log)
    const char *argv[] = {python8, "-B", helper8, "--install", root8, "--status", status8, "--receipt", receipt8,
                          *zip ? "--zip" : NULL, zip, NULL};
    g_dlaa_proc = plat_spawn(argv, log8, false);
    if (!g_dlaa_proc) return dlaa_stop("TOOLS_DAMAGED");
    snprintf(g_dlaa_stage, sizeof g_dlaa_stage, "DLAA_CHECKING");
    snprintf(g_dlaa_category, sizeof g_dlaa_category, "NONE");
    fprintf(stderr, "[launcher] DLAA module: started (%s)\n", *zip ? "from a ZIP" : "download");
}
// Prepare finished and the game files check out: the module the player accepted on the Play page, if it isn't there yet
static void dlaa_after_prepare(void) {
    if (g_dlaa_proc || dlaa_installed() || !dlaa_accepted()) return;
    g_dlaa_auto = true;
    dlaa_start(g_dlaa_setup_zip);
}

static bool dlaa_read_status(void) {  // (the same four lines as Prepare's)
    wchar_t p[2048];
    char buf[400], stage[64], category[64];
    unsigned done, total;
    DWORD n = 0;
    if (!dlaa_path(p, 2048, L"prepare\\status\\dlaa-status.txt")) return false;
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    BOOL ok = ReadFile(h, buf, sizeof buf - 1, &n, NULL);
    CloseHandle(h);
    buf[ok ? n : 0] = 0;
    if (sscanf(buf, "stage=%63[A-Z0-9_]\ncategory=%63[A-Z0-9_]\nunits_done=%u\nunits_total=%u", stage, category, &done, &total) != 4 ||
        done > total || total > 100000) return false;
    snprintf(g_dlaa_stage, sizeof g_dlaa_stage, "%s", stage);
    snprintf(g_dlaa_category, sizeof g_dlaa_category, "%s", category);
    g_dlaa_done = done, g_dlaa_total = total;
    return true;
}

static void dlaa_poll(void) {  // every frame
    static char zip[sizeof g_dlaa_zip];
    pthread_mutex_lock(&g_lock);
    snprintf(zip, sizeof zip, "%s", g_dlaa_zip);
    const bool setup = g_dlaa_zip_setup;
    g_dlaa_zip[0] = 0;
    pthread_mutex_unlock(&g_lock);
    if (*zip && !g_dlaa_proc && dlaa_accept()) {
        if (setup) snprintf(g_dlaa_setup_zip, sizeof g_dlaa_setup_zip, "%s", zip);
        else g_dlaa_auto = false, g_dlaa_show_row = true, dlaa_start(zip);
    }
    if (!g_dlaa_proc || SDL_GetTicks() < g_dlaa_poll_ms) return;
    g_dlaa_poll_ms = SDL_GetTicks() + 250;
    int code = plat_proc_wait(g_dlaa_proc, false);  // (before the status: the last one is written before it exits)
    bool read = dlaa_read_status();
    if (code < 0) return;
    g_dlaa_proc = 0;
    if (!read || (code == 0) != !strcmp(g_dlaa_stage, "READY")) return dlaa_stop("INCOMPLETE_STATUS");
    if (code) return dlaa_stop(g_dlaa_category);
    if (g_dlaa_lock != INVALID_HANDLE_VALUE) CloseHandle(g_dlaa_lock), g_dlaa_lock = INVALID_HANDLE_VALUE;
    fprintf(stderr, "[launcher] DLAA module: ready\n");
    if (g_dlaa_auto && mp4_upscale_provider_available(MP4_TAA_DLAA, NULL, 0)) {  // (chosen for this: switched on too)
        g_settings.mp4_upscale = MP4_TAA_DLAA;
        settings_save();
    }
}
// Installed and chosen, but this process started without it: NGX's Vulkan extensions are only asked for at the start
static bool dlaa_restart_needed(void) {
    if (g_dlaa_test_view) return g_dlaa_test_view == 3;
    return !g_dlaa_proc && g_settings.mp4_upscale == MP4_TAA_DLAA && dlaa_installed() && mp4_upscale_needs_restart(MP4_TAA_DLAA);
}
static void dlaa_restart(void) {
    fprintf(stderr, "[launcher] restarting for DLAA\n");
    mp4_diag_ui_shutdown();
    settings_save();
    SDL_HideWindow(g_launcher_win);
    rt_paths_restart();  // (returns only when the new process didn't start)
    SDL_ShowWindow(g_launcher_win);
    menu_notice("Couldn't restart. Close MP4ReCOMP and start it again.", 6);
}

static const char *dlaa_stage_text(void) {
    return !strcmp(g_dlaa_stage, "DLAA_DOWNLOADING") ? "Getting NVIDIA's files" :
           !strcmp(g_dlaa_stage, "DLAA_BUILDING")    ? "Building the module" :
           !strcmp(g_dlaa_stage, "DLAA_INSTALLING")  ? "Putting the module in place" : "Checking the files";
}
static const char *dlaa_failure_text(void) {
    static const struct { const char *category, *text; } T[] = {
        {"DLAA_DOWNLOAD_FAILED", "Couldn't download from NVIDIA's GitHub. Check the internet connection and try again, or use the ZIP instead."},
        {"DLAA_DOWNLOAD_MISMATCH", "A downloaded file isn't the one this version needs, so nothing was installed. Try again later."},
        {"DLAA_ZIP_WRONG_VERSION", "That ZIP isn't the version this program needs. Use the \"Get the ZIP\" link in the setup window."},
        {"DLAA_ZIP_UNREADABLE", "That file couldn't be read as a ZIP. Download it again and retry."},
        {"DLAA_FILES_IN_USE", "The module's files are in use. Close the game, then try again."},
        {"DLAA_BUILD_FAILED", "The module couldn't be built. Details: prepare\\status\\dlaa-build.log."},
        {"DLAA_BUILD_UNEXPECTED", "The built module didn't pass its check, so it wasn't installed."},
        {"LOW_SPACE", "There isn't enough free disk space (about 200 MB)."},
        {"TOOLS_DAMAGED", "The program's own tools are damaged or missing. Extract the release again."},
        {"PREPARE_FILES_DAMAGED", "The program's own files are damaged or missing. Extract the release again."},
        {"PREPARE_ALREADY_RUNNING", "The game is being prepared. Try again when that has finished."},
        {"CANCELLED", "Cancelled."},
    };
    for (auto &t : T) if (!strcmp(t.category, g_dlaa_category)) return t.text;
    return "It stopped before it finished. Details: prepare\\status\\dlaa.log.";
}

// How the step after Prepare is going, for the Play page ("": it wasn't asked for)
static void dlaa_auto_text(char *out, size_t cap) {
    char why[160] = "";
    out[0] = 0;
    if (!g_dlaa_auto && !g_dlaa_test_view) return;
    if (dlaa_running() && g_dlaa_total)
        snprintf(out, cap, "DLAA: %s, %u of %u MB", dlaa_stage_text(), dlaa_mb(g_dlaa_done), dlaa_mb(g_dlaa_total));
    else if (dlaa_running()) snprintf(out, cap, "DLAA: %s...", dlaa_stage_text());
    else if (dlaa_failed())
        snprintf(out, cap, "DLAA wasn't added. %s You can play now and set it up later in Settings > Video.", dlaa_failure_text());
    else if (dlaa_restart_needed()) snprintf(out, cap, "DLAA is installed. Restart MP4ReCOMP to turn it on.");
    else if (!mp4_upscale_provider_available(MP4_TAA_DLAA, why, sizeof why)) snprintf(out, cap, "DLAA isn't used. %s", why);
    else snprintf(out, cap, "DLAA is installed.");
}

static void SDLCALL dlaa_picked_zip(void *setup, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_dlaa_zip_setup = setup != NULL;
    snprintf(g_dlaa_zip, sizeof g_dlaa_zip, "%s", files[0]);
    pthread_mutex_unlock(&g_lock);
}

static void dlaa_dialog(float s) {
    if (!begin_question("##dlaa_module", s)) return;
    ImGui::PushTextWrapPos(0);
    popup_heading("Optional: DLAA");
    ImGui::TextWrapped("DLAA is NVIDIA's anti-aliasing for its RTX graphics cards. It isn't part of MP4ReCOMP. If you "
                       "accept, this PC downloads NVIDIA's DLSS SDK files from NVIDIA's GitHub (about 63 MB) and builds "
                       "the small module that connects them to the game.");
    ImGui::Spacing();
    ImGui::TextWrapped("By continuing you accept the NVIDIA RTX SDKs License and confirm that you are of legal age.");
    if (g_dlaa_setup) {
        ImGui::Spacing();
        ImGui::TextWrapped("The download starts by itself when the game has been prepared.");
    }
    ImGui::Spacing();
    if (ImGui::Button("Read the license", ImVec2(190 * s, 34 * s))) SDL_OpenURL(DLAA_LICENSE_URL);
    ImGui::Spacing();
    ImGui::TextDisabled("MP4ReCOMP is not affiliated with or endorsed by NVIDIA. NVIDIA and DLSS are trademarks of "
                        "NVIDIA Corporation. The game works the same without this module.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    if (popup_primary_button(g_dlaa_setup ? "Accept" : "Accept and download", ImVec2(230 * s, 40 * s))) {
        ImGui::CloseCurrentPopup();
        if (dlaa_accept() && !g_dlaa_setup) g_dlaa_auto = false, g_dlaa_show_row = true, dlaa_start("");
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120 * s, 40 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ImGui::CloseCurrentPopup();
    ImGui::Dummy(ImVec2(0, 8 * s));
    ImGui::TextDisabled("No download here? Get the ZIP in a browser, then choose it:");
    if (ImGui::Button("Get the ZIP", ImVec2(150 * s, 34 * s))) SDL_OpenURL(DLAA_ZIP_URL);
    ImGui::SameLine();
    static const SDL_DialogFileFilter zip_f[] = {{"ZIP files", "zip"}};
    if (ImGui::Button("Accept and choose the ZIP...", ImVec2(270 * s, 34 * s))) {
        ImGui::CloseCurrentPopup();
        SDL_ShowOpenFileDialog(dlaa_picked_zip, g_dlaa_setup ? &g_dlaa_setup : NULL, g_launcher_win, zip_f, 1, NULL, false);
    }
    end_question();
}

// The Play page's card before Prepare: the optional modules, off until the licence is accepted
#define DLAA_SETUP_H 86.0f
static void dlaa_setup_draw(ImDrawList *dl, float x, float y, float w, float s, bool enabled) {
    dl->AddLine(P(x, y), P(x + w, y), IM_COL32(120, 82, 141, 64), 1.0f * g_s);
    y += 12.0f;
    y += tracked(dl, F_NAV, 10.0f, x, y, IM_COL32(185, 163, 207, 255), "OPTIONAL GRAPHICS MODULES", 1.6f).y + 10.0f;
    const bool have = dlaa_installed();
    bool on = have || dlaa_accepted();
    if (toggle("##dlaa_choice", &on, x, y + 3.0f, enabled && !have && !g_dlaa_proc) || g_dlaa_test) {
        if (on || g_dlaa_test) g_dlaa_setup = true, ImGui::OpenPopup("##dlaa_module");
        else dlaa_withdraw();
        g_dlaa_test = false;
    }
    float ty = y + text(dl, F_LABEL, 14, x + 58.0f, y, C_TEXT, "DLAA").y + 1.0f;
    const bool failed = dlaa_failed();
    text(dl, F_SMALL, 11.5f, x + 58.0f, ty, failed ? C_RED : C_MUTED,
         have ? "Installed." :
         failed ? "It couldn't be added last time. Tried again after Prepare when on." :
         on ? "Accepted. Downloaded from NVIDIA (about 63 MB) after Prepare." :
              "Anti-aliasing for RTX cards. Needs your OK to NVIDIA's license, about 63 MB.", w - 58.0f);
    dlaa_dialog(s);
}

// The row at the end of Settings > Video. gs: the page's scale, s: the dialogs'
static void dlaa_ui_draw(float gs, float s, bool prepare_running) {
    bool open = g_tab_request_ext == MENU_REQUEST_DLAA_SETUP;  // ("Set up DLAA..." under Temporal AA, menu.mm)
    if (open) g_tab_request_ext = -1;
    if (g_dlaa_test_lock)
        for (int i = 0; i < opt_row_count(); i++) if (!strcmp(opt_row_label(i), "DLAA (1x)")) opt_focus_row(i);
    if (mp4_install_path().empty()) {
        if (open) menu_notice("Only a release copy can set up the DLAA module", 5);
        return;
    }
    if (open && (g_dlaa_proc || prepare_running)) open = false, g_dlaa_show_row = true;
    ImGui::Dummy(ImVec2(0, 10 * gs));
    ImVec2 cur = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(cur, ImVec2(cur.x + ImGui::GetContentRegionAvail().x, cur.y), IM_COL32(120, 82, 141, 64), 1.0f);
    ImGui::Dummy(ImVec2(0, 3 * gs));
    const bool have = dlaa_installed(), failed = dlaa_failed(), restart = dlaa_restart_needed();
    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Optional: DLAA");
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - (restart ? 330 : 160) * gs);
    if (restart) {
        if (ImGui::Button("Restart now##dlaa", ImVec2(160 * gs, 32 * gs))) dlaa_restart();
        ImGui::SameLine();
    }
    if (g_dlaa_proc) {
        if (ImGui::Button("Stop##dlaa", ImVec2(160 * gs, 32 * gs))) {
            plat_proc_kill(g_dlaa_proc), g_dlaa_proc = 0;
            dlaa_stop("CANCELLED");
        }
    } else {
        ImGui::BeginDisabled(prepare_running);
        if (ImGui::Button(have ? "Set up again..." : "Set up...", ImVec2(160 * gs, 32 * gs)) || open || g_dlaa_test)
            g_dlaa_test = g_dlaa_setup = false, ImGui::OpenPopup("##dlaa_module");
        ImGui::EndDisabled();
    }
    ImGui::PushTextWrapPos(0);
    if (g_dlaa_proc && g_dlaa_total)
        ImGui::TextDisabled("%s: %u of %u MB", dlaa_stage_text(), dlaa_mb(g_dlaa_done), dlaa_mb(g_dlaa_total));
    else if (g_dlaa_proc)
        ImGui::TextDisabled("%s...", dlaa_stage_text());
    else if (failed)
        ImGui::TextColored(ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f), "%s", dlaa_failure_text());
    else if (restart)
        ImGui::TextDisabled("Installed. Restart MP4ReCOMP to turn it on.");
    else if (have)
        ImGui::TextDisabled(g_settings.mp4_upscale == MP4_TAA_DLAA ? "Installed and chosen under Temporal AA."
                                                                   : "Installed. Choose DLAA (1x) under Temporal AA to use it.");
    else
        ImGui::TextDisabled("Not installed. It needs an RTX graphics card. NVIDIA's files come from NVIDIA, about 63 MB.");
    ImGui::PopTextWrapPos();
    if (g_dlaa_test_row || g_dlaa_show_row) ImGui::SetScrollHereY(1.0f);
    g_dlaa_show_row = false;
    dlaa_dialog(s);
}
#endif
