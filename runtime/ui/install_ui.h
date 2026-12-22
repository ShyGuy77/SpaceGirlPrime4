// REL-01D: Standalone installation reliability helpers for launcher.mm (selection preflight, interruption recovery,
// non-destructive repair/rebuild, writable-install check, safe cancellation).
// Plain C + Win32 with internal linkage only: keeps mp4recomp.dll.a byte-identical.
#pragma once
#ifdef _WIN32

static char g_mp4_mode[16] = "prepare";     // prepare | repair | rebuild | discard
static bool g_mp4_writable = true;          // install folder writable (false e.g. Program Files)
static bool g_mp4_has_staged_game = false;  // verified prepare/game/ (or legacy fresh-*/game) exists
static bool g_mp4_has_resume = false;       // incomplete preparation state detected (resumable)
static char g_mp4_resume_stage[64] = "";    // last recorded stage from prepare-state.json
static char g_mp4_resume_mode[16] = "";     // mode of interrupted run

// Async read-only selection preflight state (prepare/status/preflight.json)
static HANDLE g_mp4_pf_proc = NULL;
static uint64_t g_mp4_pf_poll_ms = 0;
static bool g_mp4_pf_done = false;
static bool g_mp4_pf_ok = false;
static char g_mp4_pf_cat[64] = "";
static char g_mp4_pf_kind[32] = "";
static double g_mp4_pf_free_gb = 0.0;
static double g_mp4_pf_need_gb = 0.0;
static bool g_mp4_cancel_popup = false;

static bool mp4_rel_join(wchar_t *out, size_t cap, const wchar_t *leaf) {
    auto root = mp4_install_path();
    if (root.empty()) return false;
    int n = _snwprintf(out, cap, L"%ls\\%ls", root.c_str(), leaf);
    return n > 0 && (size_t)n < cap;
}

static bool mp4_wfile_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool mp4_wdir_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool mp4_check_install_writable(void) {
    wchar_t p[2048];
    auto root = mp4_install_path();
    if (root.empty()) return true;
    int n = _snwprintf(p, 2048, L"%ls\\prepare\\.mp4-write-probe-%lu.tmp", root.c_str(), (unsigned long)GetCurrentProcessId());
    if (n <= 0 || n >= 2048) return false;
    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    DeleteFileW(p);
    return true;
}

static bool mp4_json_str(const char *buf, const char *key, char *out, size_t cap) {
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return false;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) out[i++] = *p++;
    out[i] = 0;
    return *p == '"';
}

static bool mp4_json_bool(const char *buf, const char *key, bool *out) {
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (!strncmp(p, "true", 4)) { *out = true; return true; }
    if (!strncmp(p, "false", 5)) { *out = false; return true; }
    return false;
}

static bool mp4_json_num(const char *buf, const char *key, double *out) {
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p) return false;
    *out = v;
    return true;
}

static void mp4_health_refresh(void) {
    g_mp4_writable = mp4_check_install_writable();
    g_mp4_has_staged_game = false;
    g_mp4_has_resume = false;
    g_mp4_resume_stage[0] = 0;
    g_mp4_resume_mode[0] = 0;
    if (mp4_install_path().empty()) return;

    wchar_t gm[2048], gr[2048], act[2048], stp[2048];
    if (mp4_rel_join(gm, 2048, L"prepare\\game\\exefs\\main") &&
        mp4_rel_join(gr, 2048, L"prepare\\game\\romfs.bin") &&
        mp4_wfile_exists(gm) && mp4_wfile_exists(gr)) {
        g_mp4_has_staged_game = true;
    } else if (mp4_rel_join(act, 2048, L"prepare\\work\\fresh-*")) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(act, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    wchar_t leaf1[512], leaf2[512];
                    _snwprintf(leaf1, 512, L"prepare\\work\\%ls\\game\\exefs\\main", fd.cFileName);
                    _snwprintf(leaf2, 512, L"prepare\\work\\%ls\\game\\romfs.bin", fd.cFileName);
                    if (mp4_rel_join(gm, 2048, leaf1) && mp4_rel_join(gr, 2048, leaf2) &&
                        mp4_wfile_exists(gm) && mp4_wfile_exists(gr)) {
                        g_mp4_has_staged_game = true;
                        break;
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    if (mp4_rel_join(stp, 2048, L"prepare\\status\\prepare-state.json")) {
        FILE *f = _wfopen(stp, L"rb");
        if (f) {
            char buf[2048];
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[n] = 0;
            char st[32] = "";
            if (mp4_json_str(buf, "state", st, sizeof st)) {
                bool incomplete = !strcmp(st, "RUNNING") || !strcmp(st, "CANCELLED");
                bool work_exists = mp4_rel_join(act, 2048, L"prepare\\work\\active") && mp4_wdir_exists(act);
                bool reb_exists = mp4_rel_join(act, 2048, L"prepare\\work\\rebuild") && mp4_wdir_exists(act);
                if (incomplete && (work_exists || reb_exists || g_mp4_has_staged_game)) {
                    g_mp4_has_resume = true;
                    mp4_json_str(buf, "stage", g_mp4_resume_stage, sizeof g_mp4_resume_stage);
                    mp4_json_str(buf, "mode", g_mp4_resume_mode, sizeof g_mp4_resume_mode);
                }
            }
        }
    }
}

static void mp4_preflight_reset(void) {
    if (g_mp4_pf_proc) {
        TerminateProcess(g_mp4_pf_proc, 1);
        CloseHandle(g_mp4_pf_proc);
        g_mp4_pf_proc = NULL;
    }
    g_mp4_pf_done = false;
    g_mp4_pf_ok = false;
    g_mp4_pf_cat[0] = 0;
    g_mp4_pf_kind[0] = 0;
    g_mp4_pf_free_gb = 0.0;
    g_mp4_pf_need_gb = 0.0;
}

static void mp4_preflight_start(const std::string &selected_utf8) {
    mp4_preflight_reset();
    auto root = mp4_install_path();
    if (root.empty() || selected_utf8.empty()) return;
    if (!mp4_check_install_writable()) {
        g_mp4_writable = false;
        g_mp4_pf_done = true;
        g_mp4_pf_ok = false;
        snprintf(g_mp4_pf_cat, sizeof g_mp4_pf_cat, "INSTALL_NOT_WRITABLE");
        return;
    }
    wchar_t py[2048], helper[2048], stdir[2048], pf_status[2048], pf_json[2048];
    if (!mp4_rel_join(py, 2048, L"tools\\python\\python.exe") ||
        !mp4_rel_join(helper, 2048, L"prepare\\src\\tools\\mp4inspect\\mp4_prepare.py") ||
        !mp4_rel_join(stdir, 2048, L"prepare\\status") ||
        !mp4_rel_join(pf_status, 2048, L"prepare\\status\\preflight-status.txt") ||
        !mp4_rel_join(pf_json, 2048, L"prepare\\status\\preflight.json") ||
        !mp4_wfile_exists(py) || !mp4_wfile_exists(helper)) {
        g_mp4_pf_done = true;
        g_mp4_pf_ok = false;
        snprintf(g_mp4_pf_cat, sizeof g_mp4_pf_cat, "TOOLS_DAMAGED");
        return;
    }
    CreateDirectoryW(stdir, NULL);
    DeleteFileW(pf_json);
    DeleteFileW(pf_status);
    std::wstring sel_w = mp4_utf16(selected_utf8);
    if (sel_w.empty()) return;
    static wchar_t cmd[16384];
    int n = _snwprintf(cmd, 16384, L"\"%ls\" -B \"%ls\" --install \"%ls\" --selected \"%ls\" --preflight --status \"%ls\"",
                       py, helper, root.c_str(), sel_w.c_str(), pf_status);
    if (n <= 0 || n >= 16384) return;
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(py, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        g_mp4_pf_proc = pi.hProcess;
        g_mp4_pf_poll_ms = SDL_GetTicks() + 60;
    }
}

static void mp4_preflight_poll(void) {
    if (!g_mp4_pf_proc) return;
    uint64_t now = SDL_GetTicks();
    if (now < g_mp4_pf_poll_ms) return;
    g_mp4_pf_poll_ms = now + 80;
    DWORD code = STILL_ACTIVE;
    if (!GetExitCodeProcess(g_mp4_pf_proc, &code) || code == STILL_ACTIVE) return;
    CloseHandle(g_mp4_pf_proc);
    g_mp4_pf_proc = NULL;
    g_mp4_pf_done = true;
    wchar_t pf_json[2048];
    if (mp4_rel_join(pf_json, 2048, L"prepare\\status\\preflight.json")) {
        FILE *f = _wfopen(pf_json, L"rb");
        if (f) {
            char buf[2048];
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[n] = 0;
            bool ok = false;
            if (mp4_json_bool(buf, "ok", &ok)) g_mp4_pf_ok = ok;
            mp4_json_str(buf, "category", g_mp4_pf_cat, sizeof g_mp4_pf_cat);
            mp4_json_str(buf, "input_kind", g_mp4_pf_kind, sizeof g_mp4_pf_kind);
            mp4_json_num(buf, "free_gb", &g_mp4_pf_free_gb);
            mp4_json_num(buf, "need_gb", &g_mp4_pf_need_gb);
            return;
        }
    }
    g_mp4_pf_ok = (code == 0);
    if (!g_mp4_pf_ok && !g_mp4_pf_cat[0]) snprintf(g_mp4_pf_cat, sizeof g_mp4_pf_cat, "PREPARE_HELPER_FAILED");
}

static const char *mp4_preflight_ready_label(void) {
    if (!strcmp(g_mp4_pf_kind, "packages_encrypted")) return "Game dump + 1.1.0 update + keys verified  \xc2\xb7  ready to prepare";
    if (!strcmp(g_mp4_pf_kind, "packages_decrypted")) return "Decrypted 1.1.0 game + update verified  \xc2\xb7  ready to prepare";
    if (!strcmp(g_mp4_pf_kind, "extracted")) return "Extracted Switch 1 v1.1.0 folder verified  \xc2\xb7  ready to prepare";
    return "Game files verified  \xc2\xb7  ready to prepare";
}

static void mp4_write_cancelled_state(void) {
    wchar_t stp[2048];
    if (!mp4_rel_join(stp, 2048, L"prepare\\status\\prepare-state.json")) return;
    FILE *f = _wfopen(stp, L"wb");
    if (!f) return;
    fprintf(f, "{\"schema\": 1, \"state\": \"CANCELLED\", \"mode\": \"%s\", \"stage\": \"%s\", \"category\": \"CANCELLED\"}\n",
            g_mp4_mode, g_mp4_stage.c_str());
    fclose(f);
}

static void mp4_cancel_running_prepare(void) {
    if (!g_mp4_job_process) return;
    fprintf(stderr, "[launcher] prepare: cancelled by user during %s\n", g_mp4_stage.c_str());
    if (g_mp4_job_object) {
        TerminateJobObject(g_mp4_job_object, 2);
    } else {
        TerminateProcess(g_mp4_job_process, 2);
    }
    WaitForSingleObject(g_mp4_job_process, 3000);
    CloseHandle(g_mp4_job_process);
    g_mp4_job_process = NULL;
    mp4_release_job();
    mp4_write_cancelled_state();
    g_mp4_stage = "BLOCKED";
    g_mp4_category = "CANCELLED";
    g_mp4_job_state = "Preparation cancelled. Verified progress is kept so you can resume later.";
    g_mp4_finished_ms = SDL_GetTicks();
    mp4_health_refresh();
}

static bool mp4_run_discard_sync(void) {
    auto root = mp4_install_path();
    if (root.empty() || g_mp4_job_process) return false;
    wchar_t py[2048], helper[2048], st[2048];
    if (!mp4_rel_join(py, 2048, L"tools\\python\\python.exe") ||
        !mp4_rel_join(helper, 2048, L"prepare\\src\\tools\\mp4inspect\\mp4_prepare.py") ||
        !mp4_rel_join(st, 2048, L"prepare\\status\\discard-status.txt"))
        return false;
    static wchar_t cmd[16384];
    int n = _snwprintf(cmd, 16384, L"\"%ls\" -B \"%ls\" --install \"%ls\" --mode discard --status \"%ls\"",
                       py, helper, root.c_str(), st);
    if (n <= 0 || n >= 16384) return false;
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(py, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root.c_str(), &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    mp4_health_refresh();
    return code == 0;
}
#endif
