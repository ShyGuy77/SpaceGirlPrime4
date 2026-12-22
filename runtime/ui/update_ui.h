// REL-01E: Standalone local update, compatibility precheck, power-loss recovery, and rollback UI helpers.
// Plain C + Win32 with internal linkage only: keeps mp4recomp.dll.a byte-identical.
#pragma once
#ifdef _WIN32

static bool g_mp4_upd_has_rollback = false;
static char g_mp4_upd_rb_ver[64] = "";
static bool g_mp4_upd_rb_has_dll = false;

static bool g_mp4_upd_interrupted = false;
static char g_mp4_upd_int_phase[64] = "";
static bool g_mp4_upd_int_prompted = false;

static bool g_mp4_upd_notice_pending = false;
static bool g_mp4_upd_notice_prompted = false;
static char g_mp4_upd_notice_action[32] = "";
static char g_mp4_upd_notice_msg[384] = "";
static bool g_mp4_upd_rebuild_needed = false;

// Async ZIP selection & inspection state
static char g_mp4_upd_picked[4096] = "";   // written from SDL file dialog thread under g_lock
static char g_mp4_upd_active_zip[4096] = "";
static HANDLE g_mp4_upd_insp_proc = NULL;
static uint64_t g_mp4_upd_insp_poll_ms = 0;
static bool g_mp4_upd_open_confirm = false;
static bool g_mp4_upd_insp_ok = false;
static char g_mp4_upd_insp_cat[64] = "";
static char g_mp4_upd_insp_msg[384] = "";
static char g_mp4_upd_insp_cur_ver[64] = "";
static char g_mp4_upd_insp_tgt_ver[64] = "";
static char g_mp4_upd_insp_sha[80] = "";
static char g_mp4_upd_insp_dll_compat[32] = "";
static char g_mp4_upd_insp_dll_note[256] = "";
static char g_mp4_upd_insp_shader_compat[32] = "";
static bool g_mp4_upd_insp_migr = false;
static char g_mp4_upd_insp_trust[256] = "";
static char g_mp4_upd_err_banner[256] = "";
static bool g_mp4_upd_test_scroll = false;

static bool mp4_upd_read_file(const wchar_t *leaf, char *buf, size_t cap) {
    wchar_t p[2048];
    if (!mp4_rel_join(p, 2048, leaf)) return false;
    FILE *f = _wfopen(p, L"rb");
    if (!f) return false;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    return n > 0;
}

static void mp4_upd_refresh(void) {
    g_mp4_upd_has_rollback = false;
    g_mp4_upd_rb_ver[0] = 0;
    g_mp4_upd_rb_has_dll = false;
    g_mp4_upd_interrupted = false;
    g_mp4_upd_int_phase[0] = 0;
    g_mp4_upd_notice_pending = false;
    g_mp4_upd_notice_action[0] = 0;
    g_mp4_upd_notice_msg[0] = 0;
    g_mp4_upd_rebuild_needed = false;
    if (mp4_install_path().empty()) return;

    static char buf[8192];
    if (mp4_upd_read_file(L"prepare\\rollback\\previous\\rollback-manifest.json", buf, sizeof buf)) {
        if (strstr(buf, "\"files\"")) {
            g_mp4_upd_has_rollback = true;
            if (!mp4_json_str(buf, "previous_version", g_mp4_upd_rb_ver, sizeof g_mp4_upd_rb_ver))
                snprintf(g_mp4_upd_rb_ver, sizeof g_mp4_upd_rb_ver, "previous version");
            const char *gl = strstr(buf, "\"gamelib_files\"");
            g_mp4_upd_rb_has_dll = gl && strstr(gl, "\"backup_rel\"") != NULL;
        }
    }

    if (mp4_upd_read_file(L"prepare\\status\\update-journal.json", buf, sizeof buf)) {
        char ph[64] = "";
        if (mp4_json_str(buf, "phase", ph, sizeof ph)) {
            if (!strcmp(ph, "STAGING") || !strcmp(ph, "BACKING_UP") || !strcmp(ph, "COMMITTING") ||
                !strcmp(ph, "VERIFYING") || !strcmp(ph, "ROLLING_BACK")) {
                g_mp4_upd_interrupted = true;
                snprintf(g_mp4_upd_int_phase, sizeof g_mp4_upd_int_phase, "%s", ph);
            }
        }
    }

    if (mp4_upd_read_file(L"prepare\\status\\update-state.json", buf, sizeof buf)) {
        bool pend = false;
        if (mp4_json_bool(buf, "notice_pending", &pend) && pend) {
            g_mp4_upd_notice_pending = true;
            mp4_json_str(buf, "action", g_mp4_upd_notice_action, sizeof g_mp4_upd_notice_action);
            mp4_json_str(buf, "message", g_mp4_upd_notice_msg, sizeof g_mp4_upd_notice_msg);
        }
    }

    if (mp4_upd_read_file(L"prepare\\status\\post-update-rebuild.json", buf, sizeof buf)) {
        char rsn[64] = "";
        if (mp4_json_str(buf, "reason", rsn, sizeof rsn) && rsn[0])
            g_mp4_upd_rebuild_needed = true;
    }
}

static void mp4_upd_insp_reset(void) {
    if (g_mp4_upd_insp_proc) {
        TerminateProcess(g_mp4_upd_insp_proc, 1);
        CloseHandle(g_mp4_upd_insp_proc);
        g_mp4_upd_insp_proc = NULL;
    }
}

static void SDLCALL mp4_upd_picked_zip(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    snprintf(g_mp4_upd_picked, sizeof g_mp4_upd_picked, "%s", files[0]);
    pthread_mutex_unlock(&g_lock);
}

static void mp4_upd_start_inspect(const char *zip_utf8) {
    mp4_upd_insp_reset();
    g_mp4_upd_err_banner[0] = 0;
    auto root = mp4_install_path();
    if (root.empty() || !zip_utf8 || !*zip_utf8) return;
    snprintf(g_mp4_upd_active_zip, sizeof g_mp4_upd_active_zip, "%s", zip_utf8);

    wchar_t py[2048], helper[2048], stdir[2048], out_json[2048], zip_w[4096];
    if (!mp4_rel_join(py, 2048, L"tools\\python\\python.exe") ||
        !mp4_rel_join(helper, 2048, L"prepare\\src\\tools\\mp4inspect\\mp4_update.py") ||
        !mp4_rel_join(stdir, 2048, L"prepare\\status") ||
        !mp4_rel_join(out_json, 2048, L"prepare\\status\\update-inspect.json") ||
        !mp4_wfile_exists(py) || !mp4_wfile_exists(helper)) {
        g_mp4_upd_insp_ok = false;
        snprintf(g_mp4_upd_insp_cat, sizeof g_mp4_upd_insp_cat, "TOOLS_DAMAGED");
        snprintf(g_mp4_upd_insp_msg, sizeof g_mp4_upd_insp_msg, "Updater tools are missing or damaged. Use ROLLBACK.cmd if recovering from a failed update.");
        g_mp4_upd_open_confirm = true;
        return;
    }
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, zip_utf8, -1, zip_w, 4096)) return;
    CreateDirectoryW(stdir, NULL);
    DeleteFileW(out_json);

    static wchar_t cmd[16384];
    int n = _snwprintf(cmd, 16384, L"\"%ls\" -B \"%ls\" --install \"%ls\" --inspect --zip \"%ls\" --out \"%ls\"",
                       py, helper, root.c_str(), zip_w, out_json);
    if (n <= 0 || n >= 16384) return;
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(py, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        g_mp4_upd_insp_proc = pi.hProcess;
        g_mp4_upd_insp_poll_ms = SDL_GetTicks() + 60;
    } else {
        g_mp4_upd_insp_ok = false;
        snprintf(g_mp4_upd_insp_cat, sizeof g_mp4_upd_insp_cat, "UPDATE_START_FAILED");
        snprintf(g_mp4_upd_insp_msg, sizeof g_mp4_upd_insp_msg, "Could not start the update verification helper.");
        g_mp4_upd_open_confirm = true;
    }
}

static void mp4_upd_poll(void) {
    static char picked[sizeof g_mp4_upd_picked];
    picked[0] = 0;
    pthread_mutex_lock(&g_lock);
    if (g_mp4_upd_picked[0]) {
        snprintf(picked, sizeof picked, "%s", g_mp4_upd_picked);
        g_mp4_upd_picked[0] = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if (picked[0]) mp4_upd_start_inspect(picked);

    if (!g_mp4_upd_insp_proc) return;
    uint64_t now = SDL_GetTicks();
    if (now < g_mp4_upd_insp_poll_ms) return;
    g_mp4_upd_insp_poll_ms = now + 80;
    DWORD code = STILL_ACTIVE;
    if (!GetExitCodeProcess(g_mp4_upd_insp_proc, &code) || code == STILL_ACTIVE) return;
    CloseHandle(g_mp4_upd_insp_proc);
    g_mp4_upd_insp_proc = NULL;

    g_mp4_upd_insp_ok = false;
    g_mp4_upd_insp_cat[0] = 0;
    g_mp4_upd_insp_msg[0] = 0;
    g_mp4_upd_insp_cur_ver[0] = 0;
    g_mp4_upd_insp_tgt_ver[0] = 0;
    g_mp4_upd_insp_sha[0] = 0;
    g_mp4_upd_insp_dll_compat[0] = 0;
    g_mp4_upd_insp_dll_note[0] = 0;
    g_mp4_upd_insp_shader_compat[0] = 0;
    g_mp4_upd_insp_migr = false;
    g_mp4_upd_insp_trust[0] = 0;

    static char buf[8192];
    if (mp4_upd_read_file(L"prepare\\status\\update-inspect.json", buf, sizeof buf)) {
        mp4_json_bool(buf, "ok", &g_mp4_upd_insp_ok);
        mp4_json_str(buf, "category", g_mp4_upd_insp_cat, sizeof g_mp4_upd_insp_cat);
        mp4_json_str(buf, "message", g_mp4_upd_insp_msg, sizeof g_mp4_upd_insp_msg);
        mp4_json_str(buf, "current_version", g_mp4_upd_insp_cur_ver, sizeof g_mp4_upd_insp_cur_ver);
        mp4_json_str(buf, "target_version", g_mp4_upd_insp_tgt_ver, sizeof g_mp4_upd_insp_tgt_ver);
        mp4_json_str(buf, "package_sha256", g_mp4_upd_insp_sha, sizeof g_mp4_upd_insp_sha);
        mp4_json_str(buf, "dll_compatibility", g_mp4_upd_insp_dll_compat, sizeof g_mp4_upd_insp_dll_compat);
        mp4_json_str(buf, "dll_note", g_mp4_upd_insp_dll_note, sizeof g_mp4_upd_insp_dll_note);
        mp4_json_str(buf, "shader_cache_compatibility", g_mp4_upd_insp_shader_compat, sizeof g_mp4_upd_insp_shader_compat);
        mp4_json_bool(buf, "migration_needed", &g_mp4_upd_insp_migr);
        mp4_json_str(buf, "trust_notice", g_mp4_upd_insp_trust, sizeof g_mp4_upd_insp_trust);
    } else {
        snprintf(g_mp4_upd_insp_cat, sizeof g_mp4_upd_insp_cat, "UPDATE_INSPECT_FAILED");
        snprintf(g_mp4_upd_insp_msg, sizeof g_mp4_upd_insp_msg, "Update verification stopped unexpectedly. See prepare\\status\\update.log.");
    }
    g_mp4_upd_open_confirm = true;
}

static void mp4_upd_dismiss_notice_sync(void) {
    g_mp4_upd_notice_pending = false;
    auto root = mp4_install_path();
    if (root.empty()) return;
    wchar_t py[2048], helper[2048];
    if (!mp4_rel_join(py, 2048, L"tools\\python\\python.exe") ||
        !mp4_rel_join(helper, 2048, L"prepare\\src\\tools\\mp4inspect\\mp4_update.py"))
        return;
    static wchar_t cmd[8192];
    int n = _snwprintf(cmd, 8192, L"\"%ls\" -B \"%ls\" --install \"%ls\" --dismiss-notice", py, helper, root.c_str());
    if (n <= 0 || n >= 8192) return;
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(py, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root.c_str(), &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 4000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static bool mp4_upd_launch_emergency_cmd(DWORD pid) {
    auto root = mp4_install_path();
    if (root.empty()) return false;
    wchar_t cmd_bat[2048];
    if (!mp4_rel_join(cmd_bat, 2048, L"ROLLBACK.cmd") || !mp4_wfile_exists(cmd_bat)) return false;
    static wchar_t cmdline[8192];
    int n = _snwprintf(cmdline, 8192, L"cmd.exe /c \"\"%ls\" --quiet --relaunch --wait-pid %lu\"",
                       cmd_bat, (unsigned long)pid);
    if (n <= 0 || n >= 8192) return false;
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE,
                        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW,
                        NULL, root.c_str(), &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static bool mp4_upd_spawn_and_exit(const char *spawn_flag, const char *zip_utf8) {
    auto root = mp4_install_path();
    if (root.empty()) return false;
    DWORD pid = GetCurrentProcessId();
    wchar_t py[2048], helper[2048], zip_w[4096];
    bool have_py = mp4_rel_join(py, 2048, L"tools\\python\\python.exe") &&
                   mp4_rel_join(helper, 2048, L"prepare\\src\\tools\\mp4inspect\\mp4_update.py") &&
                   mp4_wfile_exists(py) && mp4_wfile_exists(helper);

    bool spawned = false;
    if (have_py) {
        static wchar_t cmd[16384];
        wchar_t flag_w[64];
        MultiByteToWideChar(CP_UTF8, 0, spawn_flag, -1, flag_w, 64);
        int n = 0;
        if (zip_utf8 && *zip_utf8 && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, zip_utf8, -1, zip_w, 4096)) {
            n = _snwprintf(cmd, 16384, L"\"%ls\" -B \"%ls\" --install \"%ls\" --%ls --zip \"%ls\" --parent-pid %lu --relaunch",
                           py, helper, root.c_str(), flag_w, zip_w, (unsigned long)pid);
        } else {
            n = _snwprintf(cmd, 16384, L"\"%ls\" -B \"%ls\" --install \"%ls\" --%ls --parent-pid %lu --relaunch",
                           py, helper, root.c_str(), flag_w, (unsigned long)pid);
        }
        if (n > 0 && n < 16384) {
            STARTUPINFOW si = {};
            si.cb = sizeof si;
            PROCESS_INFORMATION pi = {};
            if (CreateProcessW(py, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root.c_str(), &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 15000);
                DWORD code = 1;
                GetExitCodeProcess(pi.hProcess, &code);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                spawned = (code == 0);
            }
        }
    }

    if (!spawned && (!strcmp(spawn_flag, "spawn-recover") || !strcmp(spawn_flag, "spawn-rollback"))) {
        spawned = mp4_upd_launch_emergency_cmd(pid);
    }

    if (!spawned) {
        snprintf(g_mp4_upd_err_banner, sizeof g_mp4_upd_err_banner,
                 "Could not start the detached updater. Close other copies of MP4ReCOMP or run ROLLBACK.cmd.");
        return false;
    }

    fprintf(stderr, "[launcher] handing off to detached updater (%s) and exiting cleanly\n", spawn_flag);
    mp4_preflight_reset();
    mp4_upd_insp_reset();
    mp4_diag_ui_shutdown();
    settings_save();
    remove("cache/running");
    if (g_launcher_win) SDL_HideWindow(g_launcher_win);
    exit(0);
    return true;
}

static void mp4_upd_startup_popups(float s, bool mp4_running) {
    if (mp4_install_path().empty() || mp4_running) return;

    if (g_mp4_upd_interrupted && !g_mp4_upd_int_prompted) {
        g_mp4_upd_int_prompted = true;
        ImGui::OpenPopup("##mp4_upd_interrupted");
    } else if ((g_mp4_upd_notice_pending || g_mp4_upd_rebuild_needed) && !g_mp4_upd_notice_prompted) {
        g_mp4_upd_notice_prompted = true;
        ImGui::OpenPopup("##mp4_upd_notice");
    }

    if (begin_question("##mp4_upd_interrupted", s)) {
        ImGui::PushTextWrapPos(540 * s);
        popup_heading("Previous update was interrupted");
        ImGui::TextWrapped("A previous local update stopped unexpectedly (phase: %s), such as from a power loss or crash. "
                           "Your saves, settings, and 28 GB game data were not touched.",
                           g_mp4_upd_int_phase[0] ? g_mp4_upd_int_phase : "unknown");
        ImGui::Spacing();
        ImGui::TextWrapped("MP4ReCOMP can restore your verified previous working version (including its compatible game library) now.");
        if (g_mp4_upd_err_banner[0]) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f), "%s", g_mp4_upd_err_banner);
        }
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        if (popup_primary_button("Recover previous version", ImVec2(250 * s, 40 * s))) {
            if (mp4_upd_spawn_and_exit("spawn-recover", "")) ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Dismiss", ImVec2(120 * s, 40 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        end_question();
    }

    if (begin_question("##mp4_upd_notice", s)) {
        ImGui::PushTextWrapPos(540 * s);
        popup_heading(g_mp4_upd_rebuild_needed ? "Update installed — rebuild needed"
                      : !strcmp(g_mp4_upd_notice_action, "rollback") || !strcmp(g_mp4_upd_notice_action, "emergency_rollback")
                          ? "Previous version restored"
                      : !strcmp(g_mp4_upd_notice_action, "auto_rollback")
                          ? "Update rolled back automatically"
                          : "Local update finished");
        if (g_mp4_upd_notice_msg[0])
            ImGui::TextWrapped("%s", g_mp4_upd_notice_msg);
        if (g_mp4_upd_rebuild_needed) {
            ImGui::Spacing();
            ImGui::TextWrapped("This update changed the game-library ABI. Your 28 GB game data, saves, and settings were "
                               "preserved — rebuild the native game library now (no 28 GB re-copy required), or roll back "
                               "in Settings > Game to restore the previous runtime + game DLL pairing.");
        }
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        if (g_mp4_upd_rebuild_needed) {
            if (popup_primary_button("Rebuild game library", ImVec2(220 * s, 40 * s))) {
                mp4_upd_dismiss_notice_sync();
                ImGui::CloseCurrentPopup();
                if (mp4_start_experiment("rebuild")) {
                    g_tab = TAB_PLAY;
                    g_mp4_compile_view = true;
                    g_mp4_compile_complete = false;
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Later", ImVec2(120 * s, 40 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                mp4_upd_dismiss_notice_sync();
                ImGui::CloseCurrentPopup();
            }
        } else {
            if (popup_primary_button("OK", ImVec2(140 * s, 40 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                mp4_upd_dismiss_notice_sync();
                ImGui::CloseCurrentPopup();
            }
        }
        end_question();
    }
}

static void mp4_upd_settings_draw(float gs, float s, bool mp4_running, bool module_busy) {
    if (mp4_install_path().empty()) return;

    ImGui::Dummy(ImVec2(0, 4 * gs));
    ImVec2 cur = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(cur, ImVec2(cur.x + ImGui::GetContentRegionAvail().x, cur.y), IM_COL32(120, 82, 141, 64), 1.0f);
    ImGui::Dummy(ImVec2(0, 3 * gs));

    bool busy = mp4_running || module_busy || (g_mp4_upd_insp_proc != NULL);
    ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "Local updates & rollback");
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - (g_mp4_upd_has_rollback ? 350 : 186) * gs);
    ImGui::BeginDisabled(busy || !g_mp4_writable);
    static const SDL_DialogFileFilter upd_zip_f[] = {{"MP4ReCOMP release ZIP", "zip"}};
    if (ImGui::Button(g_mp4_upd_insp_proc ? "Checking ZIP..." : "Install local update...", ImVec2(186 * gs, 32 * gs)))
        SDL_ShowOpenFileDialog(mp4_upd_picked_zip, NULL, g_launcher_win, upd_zip_f, 1, NULL, false);
    ImGui::EndDisabled();
    if (g_mp4_upd_has_rollback) {
        ImGui::SameLine();
        ImGui::BeginDisabled(busy || !g_mp4_writable);
        if (ImGui::Button("Roll back...", ImVec2(152 * gs, 32 * gs))) {
            g_mp4_upd_err_banner[0] = 0;
            ImGui::OpenPopup("##mp4_upd_rollback_confirm");
        }
        ImGui::EndDisabled();
    }

    ImGui::PushTextWrapPos(0);
    if (g_mp4_upd_has_rollback) {
        ImGui::TextDisabled("Installed: %s   |   Rollback backup ready: %s%s. Emergency recovery: ROLLBACK.cmd.",
                            rt_version(), g_mp4_upd_rb_ver,
                            g_mp4_upd_rb_has_dll ? " (with paired game library)" : "");
    } else {
        ImGui::TextDisabled("Installed: %s   |   Applies a local release ZIP with SHA-256 integrity checks (unsigned; saves, settings, game data, and DLAA preserved).",
                            rt_version());
    }
    if (ImGui::Button("Open releases page", ImVec2(186 * gs, 32 * gs))) SDL_OpenURL(MP4_REPO_URL "/releases");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("New versions are published there. MP4ReCOMP doesn't check for updates by itself.");
    if (g_mp4_upd_err_banner[0])
        ImGui::TextColored(ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f), "%s", g_mp4_upd_err_banner);
    ImGui::PopTextWrapPos();
    if (g_mp4_upd_test_scroll) {
        ImGui::SetScrollHereY(0.75f);
        g_mp4_upd_test_scroll = false;
    }

    if (g_mp4_upd_open_confirm) {
        g_mp4_upd_open_confirm = false;
        ImGui::OpenPopup("##mp4_upd_confirm");
    }

    if (begin_question("##mp4_upd_confirm", s)) {
        ImGui::PushTextWrapPos(560 * s);
        if (g_mp4_upd_insp_ok) {
            popup_heading("Apply verified local update?");
            ImGui::TextWrapped("Version: %s  ->  %s",
                               g_mp4_upd_insp_cur_ver[0] ? g_mp4_upd_insp_cur_ver : rt_version(),
                               g_mp4_upd_insp_tgt_ver[0] ? g_mp4_upd_insp_tgt_ver : "unknown");
            if (g_mp4_upd_insp_sha[0])
                ImGui::TextDisabled("Package SHA-256: %.24s...", g_mp4_upd_insp_sha);
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(101.f/255.f, 216.f/255.f, 171.f/255.f, 1.f),
                               "Integrity check passed (ZIP and all manifest files verified).");
            ImGui::TextColored(ImVec4(236.f/255.f, 178.f/255.f, 86.f/255.f, 1.f),
                               "%s", g_mp4_upd_insp_trust[0] ? g_mp4_upd_insp_trust
                                   : "Unsigned local package: SHA-256 verifies integrity only, not publisher authentication.");
            ImGui::Spacing();
            ImGui::TextWrapped("Game library: %s", g_mp4_upd_insp_dll_note[0] ? g_mp4_upd_insp_dll_note : g_mp4_upd_insp_dll_compat);
            if (g_mp4_upd_insp_migr)
                ImGui::TextWrapped("Layout migration: legacy installation layout will be upgraded automatically without copying 28 GB.");
            ImGui::TextDisabled("Preserved untouched: saves, settings, shader cache, fonts, mods, 28 GB game data, and optional DLAA files. "
                                "A verified backup of your current runtime and game library is saved before swapping.");
            if (g_mp4_upd_err_banner[0]) {
                ImGui::Spacing();
                ImGui::TextColored(ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f), "%s", g_mp4_upd_err_banner);
            }
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 14 * s));
            if (popup_primary_button("Apply update & restart", ImVec2(240 * s, 40 * s))) {
                if (mp4_upd_spawn_and_exit("spawn-apply", g_mp4_upd_active_zip)) ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120 * s, 40 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                ImGui::CloseCurrentPopup();
        } else {
            popup_heading("Update package rejected");
            ImGui::TextColored(ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f), "Reason: %s",
                               g_mp4_upd_insp_cat[0] ? g_mp4_upd_insp_cat : "UPDATE_REJECTED");
            ImGui::Spacing();
            ImGui::TextWrapped("%s", g_mp4_upd_insp_msg[0] ? g_mp4_upd_insp_msg : "The selected ZIP failed verification.");
            ImGui::Spacing();
            ImGui::TextDisabled("No files in your installation were changed.");
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, 14 * s));
            if (popup_primary_button("OK", ImVec2(140 * s, 40 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                ImGui::CloseCurrentPopup();
        }
        end_question();
    }

    if (begin_question("##mp4_upd_rollback_confirm", s)) {
        ImGui::PushTextWrapPos(540 * s);
        popup_heading("Roll back to previous version?");
        ImGui::TextWrapped("This will restore MP4ReCOMP %s%s from your verified local rollback backup.",
                           g_mp4_upd_rb_ver[0] ? g_mp4_upd_rb_ver : "previous version",
                           g_mp4_upd_rb_has_dll ? " along with its compatible game library" : "");
        ImGui::Spacing();
        ImGui::TextDisabled("Your saves (including any newer saves created after updating), settings, shader cache, fonts, "
                            "mods, 28 GB game data, and optional DLAA files will not be deleted.");
        if (g_mp4_upd_err_banner[0]) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f), "%s", g_mp4_upd_err_banner);
        }
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        if (popup_primary_button("Roll back & restart", ImVec2(220 * s, 40 * s))) {
            if (mp4_upd_spawn_and_exit("spawn-rollback", "")) ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120 * s, 40 * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        end_question();
    }
}
#endif
