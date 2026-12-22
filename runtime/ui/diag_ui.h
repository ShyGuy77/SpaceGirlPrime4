// DIAG-01B: Native Settings -> Diagnostics UI, System Information, Review-Before-Export,
// and Win32 folder-only PIDL actions.
// Internal linkage only (included inside launcher.mm) to preserve byte-identical mp4recomp.dll.a exports.
#pragma once

#ifdef _WIN32

namespace mp4diag_ui {
namespace {

struct RefSnap {
    const mp4diag::Snapshot *snap;
    int refs;
};

struct CollectJob {
    mp4diag::Request req;
    mp4diag::Control ctrl;
    uint64_t gen;
};

struct ExportJob {
    RefSnap *rs;
    wchar_t folder[mp4diag::MaxPath];
    mp4diag::Control ctrl;
    mp4diag::Output out;
};

struct SysInfoView {
    char program[64];
    char renderer[32];
    char game_target[32];
    char os[96];
    char arch[32];
    char cpu[160];
    char cores[32];
    char ram_mib[32];
    char gpu[200];
    char vendor[48];
    char driver[64];
    char vram_ded[32];
    char vram_shr[32];
    char req_aa[32];
    char req_af[32];
    char req_screen[32];
    char req_hdr[32];
    char req_pacing[32];
};

struct UiState {
    pthread_mutex_t lock;
    bool initialized;
    bool open_once;
    uint64_t generation;
    uint64_t last_prep_finished_ms;
    mp4diag::Scope scope;

    // Active reviewed snapshot (ref-counted so an active export can safely hold it)
    RefSnap *current;
    bool has_sysinfo;
    SysInfoView sys;

    // Collect worker state
    HANDLE collect_thread;
    CollectJob *collect_job;
    bool collect_done;
    mp4diag::Result collect_result;
    const mp4diag::Snapshot *collect_out;
    uint64_t collect_out_gen;
    bool pending_recollect;
    char collect_status[160];
    bool collect_is_error;

    // Review state
    int selected_member;
    unsigned preview_page;
    int selected_launcher_src;
    int selected_gameplay_src;
    bool reviewed;

    // Folder picker -> UI handoff
    bool has_picked_export_dir;
    char picked_export_dir_utf8[2048];

    // Export worker state
    HANDLE export_thread;
    ExportJob *export_job;
    bool export_done;
    mp4diag::Result export_result;
    bool export_ok;
    char export_status[192];
    char export_path_utf8[2048];
    wchar_t export_folder_w[mp4diag::MaxPath];

    // Local folder action feedback (never persisted or logged)
    char folder_msg[192];
    bool folder_msg_err;
};

static UiState *g_ui = nullptr;

static UiState *ui_get(void) {
    if (!g_ui) {
        g_ui = (UiState *)calloc(1, sizeof(UiState));
        if (g_ui) {
            pthread_mutex_init(&g_ui->lock, nullptr);
            g_ui->initialized = true;
            g_ui->scope = mp4diag::Both;
            g_ui->selected_member = 0;
            g_ui->selected_launcher_src = -1;
            g_ui->selected_gameplay_src = -1;
        }
    }
    return g_ui;
}

static void refsnap_release(RefSnap *rs) {
    if (!rs) return;
    if (--rs->refs <= 0) {
        if (rs->snap) mp4diag::release(rs->snap);
        free(rs);
    }
}

static const mp4diag::Member *find_member(const mp4diag::Snapshot *s, const char *name) {
    if (!s || !name) return nullptr;
    for (unsigned i = 0; i < s->count; ++i) {
        if (strcmp(s->members[i].name, name) == 0) return &s->members[i];
    }
    return nullptr;
}

// Lightweight literal JSON value extractor for known flat fields in system.json / settings.json.
static void json_field(const char *json, unsigned len, const char *key, char *out, size_t cap) {
    snprintf(out, cap, "Unknown");
    if (!json || !len || !key || !cap) return;
    char pat[80];
    int pn = snprintf(pat, sizeof pat, "\"%s\":", key);
    if (pn <= 0 || (unsigned)pn >= sizeof pat) return;
    const char *end = json + len;
    const char *p = json;
    while (p < end) {
        const char *hit = strstr(p, pat);
        if (!hit || hit >= end) return;
        p = hit + pn;
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        if (p >= end) return;
        if (*p == '"') {
            ++p;
            size_t o = 0;
            while (p < end && *p != '"' && o + 1 < cap) {
                if (*p == '\\' && p + 1 < end) ++p;
                out[o++] = *p++;
            }
            out[o] = 0;
            if (!out[0] || strcmp(out, "unknown") == 0) snprintf(out, cap, "Unknown");
            return;
        }
        size_t o = 0;
        while (p < end && *p != ',' && *p != '}' && *p != '\n' && *p != '\r' && *p != ' ' && o + 1 < cap) {
            out[o++] = *p++;
        }
        out[o] = 0;
        if (!out[0] || strcmp(out, "null") == 0 || strcmp(out, "unknown") == 0) snprintf(out, cap, "Unknown");
        return;
    }
}

static void parse_sysinfo(const mp4diag::Snapshot *s, SysInfoView *v) {
    memset(v, 0, sizeof *v);
    const mp4diag::Member *sysm = find_member(s, "system.json");
    const mp4diag::Member *setm = find_member(s, "settings.json");
    if (sysm) {
        json_field(sysm->bytes, sysm->size, "program", v->program, sizeof v->program);
        json_field(sysm->bytes, sysm->size, "renderer_build", v->renderer, sizeof v->renderer);
        json_field(sysm->bytes, sysm->size, "game_target", v->game_target, sizeof v->game_target);
        json_field(sysm->bytes, sysm->size, "os", v->os, sizeof v->os);
        json_field(sysm->bytes, sysm->size, "arch", v->arch, sizeof v->arch);
        json_field(sysm->bytes, sysm->size, "cpu", v->cpu, sizeof v->cpu);
        json_field(sysm->bytes, sysm->size, "logical_processors", v->cores, sizeof v->cores);
        json_field(sysm->bytes, sysm->size, "ram_mib", v->ram_mib, sizeof v->ram_mib);
        json_field(sysm->bytes, sysm->size, "gpu", v->gpu, sizeof v->gpu);
        json_field(sysm->bytes, sysm->size, "vendor", v->vendor, sizeof v->vendor);
        json_field(sysm->bytes, sysm->size, "driver_dxgi", v->driver, sizeof v->driver);
        json_field(sysm->bytes, sysm->size, "dedicated_video_mib", v->vram_ded, sizeof v->vram_ded);
        json_field(sysm->bytes, sysm->size, "shared_system_mib", v->vram_shr, sizeof v->vram_shr);
    } else {
        snprintf(v->program, sizeof v->program, "Unknown");
        snprintf(v->renderer, sizeof v->renderer, "Unknown");
        snprintf(v->game_target, sizeof v->game_target, "Unknown");
        snprintf(v->os, sizeof v->os, "Unknown");
        snprintf(v->arch, sizeof v->arch, "Unknown");
        snprintf(v->cpu, sizeof v->cpu, "Unknown");
        snprintf(v->cores, sizeof v->cores, "Unknown");
        snprintf(v->ram_mib, sizeof v->ram_mib, "Unknown");
        snprintf(v->gpu, sizeof v->gpu, "Unknown");
        snprintf(v->vendor, sizeof v->vendor, "Unknown");
        snprintf(v->driver, sizeof v->driver, "Unknown");
        snprintf(v->vram_ded, sizeof v->vram_ded, "Unknown");
        snprintf(v->vram_shr, sizeof v->vram_shr, "Unknown");
    }
    if (setm) {
        json_field(setm->bytes, setm->size, "requested_aa", v->req_aa, sizeof v->req_aa);
        json_field(setm->bytes, setm->size, "af", v->req_af, sizeof v->req_af);
        json_field(setm->bytes, setm->size, "screen", v->req_screen, sizeof v->req_screen);
        json_field(setm->bytes, setm->size, "hdr", v->req_hdr, sizeof v->req_hdr);
        json_field(setm->bytes, setm->size, "pacing", v->req_pacing, sizeof v->req_pacing);
    } else {
        snprintf(v->req_aa, sizeof v->req_aa, "Unknown");
        snprintf(v->req_af, sizeof v->req_af, "Unknown");
        snprintf(v->req_screen, sizeof v->req_screen, "Unknown");
        snprintf(v->req_hdr, sizeof v->req_hdr, "Unknown");
        snprintf(v->req_pacing, sizeof v->req_pacing, "Unknown");
    }
}

static bool wide_to_utf8(const wchar_t *w, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    if (!w || !*w) return false;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, nullptr, nullptr);
    return n > 0;
}

static bool utf8_to_wide_dir(const char *u, wchar_t *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    if (!u || !*u) return false;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, u, -1, out, (int)cap);
    if (n <= 0) return false;
    for (wchar_t *p = out; *p; ++p) if (*p == L'/') *p = L'\\';
    return true;
}

// Win32 folder-only PIDL action while lease is held pinned. Never builds shell commands or opens files.
static bool open_pinned_folder_pidl(const mp4diag::Directory *lease) {
    if (!lease || !lease->path[0]) return false;
    const wchar_t *disp = (!wcsncmp(lease->path, L"\\\\?\\", 4)) ? (lease->path + 4) : lease->path;
    if (!*disp) return false;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool uninit = (co == S_OK || co == S_FALSE);
    PIDLIST_ABSOLUTE pidl = nullptr;
    bool opened = false;
    if (SUCCEEDED(SHParseDisplayName(disp, nullptr, &pidl, 0, nullptr)) && pidl) {
        if (SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0))) {
            opened = true;
        } else {
            SHELLEXECUTEINFOW sei = {};
            sei.cbSize = sizeof sei;
            sei.fMask = SEE_MASK_IDLIST;
            sei.lpVerb = L"explore";
            sei.lpIDList = pidl;
            sei.nShow = SW_SHOWNORMAL;
            opened = ShellExecuteExW(&sei) != FALSE;
        }
        CoTaskMemFree(pidl);
    }
    if (uninit) CoUninitialize();
    return opened;
}

static void action_open_kind_folder(UiState *st, mp4diag::Kind kind, const char *label) {
    mp4diag::Request *req = (mp4diag::Request *)calloc(1, sizeof(mp4diag::Request));
    mp4diag::Directory *lease = (mp4diag::Directory *)calloc(1, sizeof(mp4diag::Directory));
    if (!req || !lease) {
        free(req);
        free(lease);
        snprintf(st->folder_msg, sizeof st->folder_msg, "Out of memory opening %s.", label);
        st->folder_msg_err = true;
        return;
    }
    mp4diag::Control ctrl = {};
    ctrl.deadline = GetTickCount64() + 5000ULL;
    if (!mp4_diag_request(req, st->scope)) {
        snprintf(st->folder_msg, sizeof st->folder_msg, "Could not resolve local %s.", label);
        st->folder_msg_err = true;
    } else {
        mp4diag::Result res = mp4diag::locate(req, kind, &ctrl, lease);
        if (res == mp4diag::Ok) {
            bool ok = open_pinned_folder_pidl(lease);
            mp4diag::unpin(lease);
            if (ok) {
                snprintf(st->folder_msg, sizeof st->folder_msg, "Opened %s in Explorer.", label);
                st->folder_msg_err = false;
            } else {
                snprintf(st->folder_msg, sizeof st->folder_msg, "Could not open %s in Explorer.", label);
                st->folder_msg_err = true;
            }
        } else {
            mp4diag::unpin(lease);
            if (res == mp4diag::Denied)
                snprintf(st->folder_msg, sizeof st->folder_msg, "%s is not present or not a safe local folder.", label);
            else
                snprintf(st->folder_msg, sizeof st->folder_msg, "%s: %s", label, mp4diag::message(res));
            st->folder_msg_err = true;
        }
    }
    free(lease);
    free(req);
}

static void action_open_export_folder(UiState *st) {
    if (!st->export_folder_w[0]) return;
    mp4diag::Directory *lease = (mp4diag::Directory *)calloc(1, sizeof(mp4diag::Directory));
    if (!lease) {
        snprintf(st->folder_msg, sizeof st->folder_msg, "Out of memory opening report folder.");
        st->folder_msg_err = true;
        return;
    }
    mp4diag::Control ctrl = {};
    ctrl.deadline = GetTickCount64() + 5000ULL;
    if (mp4diag::pin(lease, st->export_folder_w, &ctrl)) {
        bool ok = open_pinned_folder_pidl(lease);
        mp4diag::unpin(lease);
        snprintf(st->folder_msg, sizeof st->folder_msg,
                 ok ? "Opened report folder in Explorer." : "Could not open report folder in Explorer.");
        st->folder_msg_err = !ok;
    } else {
        mp4diag::unpin(lease);
        snprintf(st->folder_msg, sizeof st->folder_msg, "Report folder is no longer available or safe.");
        st->folder_msg_err = true;
    }
    free(lease);
}

static DWORD WINAPI collect_worker_proc(LPVOID arg) {
    CollectJob *job = (CollectJob *)arg;
    const mp4diag::Snapshot *snap = nullptr;
    mp4diag::Result res = mp4diag::collect(&job->req, &job->ctrl, &snap);
    UiState *st = g_ui;
    if (st) {
        pthread_mutex_lock(&st->lock);
        st->collect_result = res;
        st->collect_out = snap;
        st->collect_out_gen = job->gen;
        st->collect_done = true;
        pthread_mutex_unlock(&st->lock);
    } else if (snap) {
        mp4diag::release(snap);
    }
    return 0;
}

static DWORD WINAPI export_worker_proc(LPVOID arg) {
    ExportJob *job = (ExportJob *)arg;
    mp4diag::Result res = mp4diag::export_zip(job->rs->snap, job->folder, &job->ctrl, &job->out);
    UiState *st = g_ui;
    if (st) {
        pthread_mutex_lock(&st->lock);
        st->export_result = res;
        st->export_done = true;
        pthread_mutex_unlock(&st->lock);
    }
    return 0;
}

static void start_collect_now(UiState *st) {
    if (st->collect_thread) return;
    CollectJob *job = (CollectJob *)calloc(1, sizeof(CollectJob));
    if (!job) {
        snprintf(st->collect_status, sizeof st->collect_status, "Out of memory starting collection.");
        st->collect_is_error = true;
        return;
    }
    if (!mp4_diag_request(&job->req, st->scope)) {
        free(job);
        snprintf(st->collect_status, sizeof st->collect_status, "Could not resolve local diagnostic paths.");
        st->collect_is_error = true;
        return;
    }
    job->ctrl.cancel = 0;
    job->ctrl.deadline = GetTickCount64() + 5000ULL;
    job->gen = st->generation;
    st->collect_job = job;
    st->collect_done = false;
    st->collect_out = nullptr;
    st->pending_recollect = false;
    st->collect_is_error = false;
    snprintf(st->collect_status, sizeof st->collect_status, "Collecting local diagnostics...");
    st->collect_thread = CreateThread(nullptr, 0, collect_worker_proc, job, 0, nullptr);
    if (!st->collect_thread) {
        free(job);
        st->collect_job = nullptr;
        snprintf(st->collect_status, sizeof st->collect_status, "Could not start collection thread.");
        st->collect_is_error = true;
    }
}

static void request_refresh(UiState *st) {
    if (!st) return;
    st->generation++;
    st->reviewed = false;
    st->preview_page = 0;
    st->folder_msg[0] = 0;
    st->last_prep_finished_ms = g_mp4_finished_ms;
    if (st->collect_thread && st->collect_job) {
        InterlockedExchange(&st->collect_job->ctrl.cancel, 1);
        st->pending_recollect = true;
        snprintf(st->collect_status, sizeof st->collect_status, "Refreshing...");
        st->collect_is_error = false;
    } else {
        start_collect_now(st);
    }
}

static void pick_default_sources(UiState *st) {
    st->selected_launcher_src = -1;
    st->selected_gameplay_src = -1;
    if (!st->current || !st->current->snap) return;
    const mp4diag::Snapshot *s = st->current->snap;
    auto is_ready_src = [](const mp4diag::Source &src) {
        return strcmp(src.status, "included") == 0 || strcmp(src.status, "truncated") == 0;
    };
    for (unsigned i = 0; i < s->ns; ++i) {
        const mp4diag::Source &src = s->sources[i];
        if (src.category == mp4diag::Launcher && is_ready_src(src)) {
            if (st->selected_launcher_src < 0 || strcmp(src.name, "launcher/prepare.log") == 0)
                st->selected_launcher_src = (int)i;
        }
        if (src.category == mp4diag::Gameplay && is_ready_src(src)) {
            if (st->selected_gameplay_src < 0 || strcmp(src.name, "gameplay/play.log") == 0)
                st->selected_gameplay_src = (int)i;
        }
    }
}

static void start_export_now(UiState *st, const char *folder_utf8) {
    if (!st || st->export_thread || !st->current || !st->current->snap || !st->reviewed) return;
    ExportJob *job = (ExportJob *)calloc(1, sizeof(ExportJob));
    if (!job) {
        snprintf(st->export_status, sizeof st->export_status, "Out of memory starting export.");
        st->export_ok = false;
        return;
    }
    if (!utf8_to_wide_dir(folder_utf8, job->folder, mp4diag::MaxPath)) {
        free(job);
        snprintf(st->export_status, sizeof st->export_status, "Invalid local destination folder.");
        st->export_ok = false;
        return;
    }
    job->rs = st->current;
    job->rs->refs++;
    job->ctrl.cancel = 0;
    job->ctrl.deadline = GetTickCount64() + 5000ULL;
    st->export_job = job;
    st->export_done = false;
    st->export_ok = false;
    st->export_path_utf8[0] = 0;
    st->export_folder_w[0] = 0;
    snprintf(st->export_status, sizeof st->export_status, "Writing and verifying local ZIP report...");
    st->export_thread = CreateThread(nullptr, 0, export_worker_proc, job, 0, nullptr);
    if (!st->export_thread) {
        refsnap_release(job->rs);
        free(job);
        st->export_job = nullptr;
        snprintf(st->export_status, sizeof st->export_status, "Could not start export thread.");
        st->export_ok = false;
    }
}

static void SDLCALL picked_export_folder_cb(void *, const char *const *list, int) {
    UiState *st = g_ui;
    if (!st || !list || !list[0] || !list[0][0]) return;
    pthread_mutex_lock(&st->lock);
    snprintf(st->picked_export_dir_utf8, sizeof st->picked_export_dir_utf8, "%s", list[0]);
    st->has_picked_export_dir = true;
    pthread_mutex_unlock(&st->lock);
}

static void poll_workers(UiState *st) {
    if (!st) return;
    // 1. Poll collect worker
    if (st->collect_thread) {
        bool done = false;
        pthread_mutex_lock(&st->lock);
        done = st->collect_done;
        pthread_mutex_unlock(&st->lock);
        if (done && WaitForSingleObject(st->collect_thread, 0) == WAIT_OBJECT_0) {
            CloseHandle(st->collect_thread);
            st->collect_thread = nullptr;
            free(st->collect_job);
            st->collect_job = nullptr;

            mp4diag::Result res = st->collect_result;
            const mp4diag::Snapshot *snap = st->collect_out;
            uint64_t gen = st->collect_out_gen;
            st->collect_out = nullptr;
            st->collect_done = false;

            if (gen != st->generation) {
                if (snap) mp4diag::release(snap);
            } else if (res == mp4diag::Ok && snap) {
                RefSnap *rs = (RefSnap *)calloc(1, sizeof(RefSnap));
                if (rs) {
                    rs->snap = snap;
                    rs->refs = 1;
                    refsnap_release(st->current);
                    st->current = rs;
                    parse_sysinfo(snap, &st->sys);
                    st->has_sysinfo = true;
                    st->selected_member = 0;
                    st->preview_page = 0;
                    st->reviewed = false;
                    pick_default_sources(st);
                    snprintf(st->collect_status, sizeof st->collect_status, "Snapshot ready (%s)", snap->stamp);
                    st->collect_is_error = false;
                } else {
                    mp4diag::release(snap);
                    snprintf(st->collect_status, sizeof st->collect_status, "Out of memory storing snapshot.");
                    st->collect_is_error = true;
                }
            } else {
                if (snap) mp4diag::release(snap);
                snprintf(st->collect_status, sizeof st->collect_status, "Collection failed: %s", mp4diag::message(res));
                st->collect_is_error = (res != mp4diag::Cancelled);
            }

            if (st->pending_recollect) start_collect_now(st);
        }
    }

    // 2. Poll pending folder picker callback
    char picked[2048];
    picked[0] = 0;
    pthread_mutex_lock(&st->lock);
    if (st->has_picked_export_dir) {
        snprintf(picked, sizeof picked, "%s", st->picked_export_dir_utf8);
        st->has_picked_export_dir = false;
        st->picked_export_dir_utf8[0] = 0;
    }
    pthread_mutex_unlock(&st->lock);
    if (picked[0]) start_export_now(st, picked);

    // 3. Poll export worker
    if (st->export_thread) {
        bool done = false;
        pthread_mutex_lock(&st->lock);
        done = st->export_done;
        pthread_mutex_unlock(&st->lock);
        if (done && WaitForSingleObject(st->export_thread, 0) == WAIT_OBJECT_0) {
            CloseHandle(st->export_thread);
            st->export_thread = nullptr;
            ExportJob *job = st->export_job;
            st->export_job = nullptr;
            st->export_done = false;
            mp4diag::Result res = st->export_result;
            if (res == mp4diag::Ok && job) {
                st->export_ok = true;
                wide_to_utf8(job->out.path, st->export_path_utf8, sizeof st->export_path_utf8);
                wcsncpy(st->export_folder_w, job->folder, mp4diag::MaxPath - 1);
                st->export_folder_w[mp4diag::MaxPath - 1] = 0;
                snprintf(st->export_status, sizeof st->export_status, "Diagnostic report saved locally.");
            } else {
                st->export_ok = false;
                st->export_path_utf8[0] = 0;
                st->export_folder_w[0] = 0;
                snprintf(st->export_status, sizeof st->export_status, "Export failed: %s", mp4diag::message(res));
            }
            if (job) {
                refsnap_release(job->rs);
                free(job);
            }
        }
    }
}

static ImFont *find_body_font(void) {
    ImFontAtlas *atlas = ImGui::GetIO().Fonts;
    if (!atlas) return nullptr;
    for (int i = 0; i < atlas->Fonts.Size; ++i) {
        ImFont *f = atlas->Fonts[i];
        if (!f || f->FontSize < 28.0f) continue;
        const char *nm = f->GetDebugName();
        if (nm && strstr(nm, "Exo2-Regular")) return f;
    }
    return nullptr;
}

static void draw_section_hdr(float s, ImFont *font_hdr, const char *title) {
    ImGui::Dummy(ImVec2(0, 6.0f * s));
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float w = ImGui::GetContentRegionAvail().x;
    if (font_hdr) ImGui::PushFont(font_hdr);
    ImGui::SetWindowFontScale(0.58f);
    ImGui::TextColored(ImVec4(198.f/255.f, 152.f/255.f, 248.f/255.f, 1.0f), "%s", title);
    ImGui::SetWindowFontScale(1.0f);
    if (font_hdr) ImGui::PopFont();
    float y = ImGui::GetCursorScreenPos().y;
    dl->AddLine(ImVec2(p.x, y - 2.0f * s), ImVec2(p.x + w, y - 2.0f * s), IM_COL32(120, 82, 141, 88), 1.0f);
    ImGui::Dummy(ImVec2(0, 4.0f * s));
}

static ImVec4 status_color(const char *status) {
    if (!status) return ImVec4(180.f/255.f, 170.f/255.f, 195.f/255.f, 1.f);
    if (strcmp(status, "included") == 0) return ImVec4(101.f/255.f, 216.f/255.f, 171.f/255.f, 1.f);
    if (strcmp(status, "truncated") == 0 || strcmp(status, "withheld") == 0)
        return ImVec4(236.f/255.f, 178.f/255.f, 86.f/255.f, 1.f);
    if (strcmp(status, "failed") == 0) return ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f);
    return ImVec4(165.f/255.f, 152.f/255.f, 182.f/255.f, 1.f);
}

static void fmt_bytes(unsigned sz, char *out, size_t cap) {
    if (sz >= 1024u * 1024u) snprintf(out, cap, "%.1f MiB", (double)sz / (1024.0 * 1024.0));
    else if (sz >= 1024u) snprintf(out, cap, "%.1f KiB", (double)sz / 1024.0);
    else snprintf(out, cap, "%u B", sz);
}

static void draw_tail_box(const char *child_id, float s, const mp4diag::Snapshot *snap, const mp4diag::Source *src) {
    const mp4diag::Member *m = (snap && src) ? find_member(snap, src->name) : nullptr;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(14.f/255.f, 10.f/255.f, 22.f/255.f, 0.88f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(120.f/255.f, 82.f/255.f, 141.f/255.f, 0.45f));
    ImGui::BeginChild(child_id, ImVec2(0, 114.0f * s), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    if (!m || !m->size) {
        ImGui::TextDisabled("No recognized events in this source.");
    } else {
        // Show the last ~10 lines (bounded to <= 2048 bytes) strictly via TextUnformatted.
        const char *base = m->bytes;
        const char *end = m->bytes + m->size;
        const char *p = end;
        int lines = 0;
        while (p > base && (size_t)(end - p) < 2048) {
            --p;
            if (*p == '\n' && p + 1 < end) {
                if (++lines >= 10) { ++p; break; }
            }
        }
        ImGui::TextUnformatted(p, end);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
}

static void draw_category_section(UiState *st, float s, ImFont *font_hdr, ImFont *font_body,
                                  mp4diag::Scope cat, const char *section_title,
                                  const char *empty_text, const char *child_id, int *selected_idx) {
    draw_section_hdr(s, font_hdr, section_title);
    const mp4diag::Snapshot *snap = st->current ? st->current->snap : nullptr;

    // Local folder buttons (strictly folder-only PIDL via mp4diag::locate)
    if (cat == mp4diag::Launcher) {
        if (ImGui::Button("Open Prepare Folder##diag_prep", ImVec2(0, 30.0f * s)))
            action_open_kind_folder(st, mp4diag::Prep, "Prepare folder");
        ImGui::SameLine();
        if (ImGui::Button("Open Program Folder##diag_lprog", ImVec2(0, 30.0f * s)))
            action_open_kind_folder(st, mp4diag::Gui, "Program folder");
    } else {
        if (ImGui::Button("Open Gameplay Logs Folder##diag_glogs", ImVec2(0, 30.0f * s)))
            action_open_kind_folder(st, mp4diag::Play, "Gameplay logs folder");
        ImGui::SameLine();
        if (ImGui::Button("Open Program Folder##diag_gprog", ImVec2(0, 30.0f * s)))
            action_open_kind_folder(st, mp4diag::Gui, "Program folder");
    }
    ImGui::Dummy(ImVec2(0, 4.0f * s));

    if (!snap) {
        if (font_body) ImGui::PushFont(font_body);
        ImGui::TextDisabled("%s", st->collect_thread ? "Collecting diagnostics..." : empty_text);
        if (font_body) ImGui::PopFont();
        return;
    }

    if (!(st->scope & cat)) {
        if (font_body) ImGui::PushFont(font_body);
        ImGui::TextDisabled("Excluded by current scope filter. Switch scope to include %s diagnostics.",
                            cat == mp4diag::Launcher ? "Launcher" : "Gameplay");
        if (font_body) ImGui::PopFont();
        return;
    }

    // Gameplay session card (DIAG-02): the backend's session lines, literally the same text as in summary.txt.
    // Window figures are maxima per reporting window; unknown measurements say so instead of showing zero.
    if (cat == mp4diag::Gameplay && snap->card[0]) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(20.f/255.f, 14.f/255.f, 32.f/255.f, 0.85f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(120.f/255.f, 82.f/255.f, 141.f/255.f, 0.45f));
        ImGui::BeginChild("##diag_gperf", ImVec2(0, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
        ImGui::TextColored(ImVec4(212.f/255.f, 155.f/255.f, 248.f/255.f, 1.f), "Observed Gameplay Sessions");
        if (font_body) ImGui::PushFont(font_body);
        ImGui::PushTextWrapPos(0.0f);
        for (const char *line = snap->card; *line;) {
            const char *eol = strchr(line, '\n');
            if (!eol) eol = line + strlen(line);
            ImGui::TextUnformatted(line, eol);
            line = *eol ? eol + 1 : eol;
        }
        for (unsigned i = 0; i < snap->ns; ++i) {
            const mp4diag::Source &src = snap->sources[i];
            if (src.category == mp4diag::Gameplay && src.obs.crash && (!strcmp(src.status, "included") || !strcmp(src.status, "truncated")))
                ImGui::TextColored(ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f),
                                   "%s: crash marker recorded in log.", src.name);
        }
        ImGui::PopTextWrapPos();
        if (font_body) ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        ImGui::Dummy(ImVec2(0, 4.0f * s));
    }

    int included_count = 0;
    int first_included = -1;
    if (font_body) ImGui::PushFont(font_body);
    for (unsigned i = 0; i < snap->ns; ++i) {
        const mp4diag::Source &src = snap->sources[i];
        if (src.category != cat) continue;
        bool has_data = (strcmp(src.status, "included") == 0 || strcmp(src.status, "truncated") == 0);
        if (has_data) {
            ++included_count;
            if (first_included < 0) first_included = (int)i;
        }
        bool is_sel = (*selected_idx == (int)i);
        char line[220];
        if (src.utc[0]) {
            snprintf(line, sizeof line, "%s  [%s]  %s  (%s, omitted: %u)",
                     src.name, src.status, src.reason ? src.reason : "", src.utc, src.omitted);
        } else {
            snprintf(line, sizeof line, "%s  [%s]  %s",
                     src.name, src.status, src.reason ? src.reason : "");
        }
        ImGui::PushStyleColor(ImGuiCol_Text, status_color(src.status));
        ImGui::PushID((int)i + (cat == mp4diag::Launcher ? 1000 : 2000));
        if (has_data) {
            if (ImGui::Selectable(line, is_sel)) *selected_idx = (int)i;
        } else {
            ImGui::TextUnformatted(line);
        }
        ImGui::PopID();
        ImGui::PopStyleColor();
    }
    if (font_body) ImGui::PopFont();

    if (included_count == 0) {
        if (font_body) ImGui::PushFont(font_body);
        ImGui::TextDisabled("%s", empty_text);
        if (font_body) ImGui::PopFont();
        return;
    }

    if (*selected_idx < 0 || (unsigned)(*selected_idx) >= snap->ns ||
        snap->sources[*selected_idx].category != cat ||
        (strcmp(snap->sources[*selected_idx].status, "included") != 0 &&
         strcmp(snap->sources[*selected_idx].status, "truncated") != 0)) {
        *selected_idx = first_included;
    }

    if (*selected_idx >= 0) {
        const mp4diag::Source &sel = snap->sources[*selected_idx];
        ImGui::Dummy(ImVec2(0, 3.0f * s));
        if (font_body) ImGui::PushFont(font_body);
        ImGui::TextDisabled("Sanitized tail excerpt — %s (recognized ASCII events only):", sel.name);
        if (font_body) ImGui::PopFont();
        draw_tail_box(child_id, s, snap, &sel);
    }
}

static void on_open(void) {
    UiState *st = ui_get();
    if (!st) return;
    if (!st->open_once || !st->current || st->last_prep_finished_ms != g_mp4_finished_ms) {
        st->open_once = true;
        request_refresh(st);
    }
}

static void cancel_collect(void) {
    UiState *st = g_ui;
    if (!st) return;
    st->pending_recollect = false;
    if (st->collect_thread && st->collect_job) {
        InterlockedExchange(&st->collect_job->ctrl.cancel, 1);
    }
}

static void shutdown(void) {
    UiState *st = g_ui;
    if (!st) return;
    st->pending_recollect = false;
    if (st->collect_thread && st->collect_job) {
        InterlockedExchange(&st->collect_job->ctrl.cancel, 1);
        WaitForSingleObject(st->collect_thread, 8000);
        CloseHandle(st->collect_thread);
        st->collect_thread = nullptr;
        free(st->collect_job);
        st->collect_job = nullptr;
    }
    if (st->collect_out) {
        mp4diag::release(st->collect_out);
        st->collect_out = nullptr;
    }
    if (st->export_thread && st->export_job) {
        InterlockedExchange(&st->export_job->ctrl.cancel, 1);
        WaitForSingleObject(st->export_thread, 8000);
        CloseHandle(st->export_thread);
        st->export_thread = nullptr;
        refsnap_release(st->export_job->rs);
        free(st->export_job);
        st->export_job = nullptr;
    }
    refsnap_release(st->current);
    st->current = nullptr;
    if (st->initialized) {
        pthread_mutex_destroy(&st->lock);
        st->initialized = false;
    }
    free(st);
    g_ui = nullptr;
}

static void draw(float s, SDL_Window *win, ImFont *font_hdr, ImFont *font_small) {
    UiState *st = ui_get();
    if (!st) return;
    if (!st->open_once) on_open();
    if (st->last_prep_finished_ms != g_mp4_finished_ms && !st->collect_thread) {
        request_refresh(st);
    }
    poll_workers(st);
    ImFont *font_body = find_body_font();
    (void)font_small;

    // UIX-03: page title "Diagnostics" is now rendered in the dedicated top-level Diagnostics header page.
    (void)font_hdr;
    if (font_body) ImGui::PushFont(font_body);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Collect information to help troubleshoot MP4ReCOMP. Reports are saved locally. Review the contents before sharing.");
    ImGui::PopTextWrapPos();
    if (font_body) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 4.0f * s));

    // Scope & Refresh bar
    int scope_idx = (st->scope == mp4diag::Both) ? 0 : (st->scope == mp4diag::Launcher) ? 1 : 2;
    static const char *const k_scopes[3] = {"Scope: Both (Launcher + Gameplay)", "Scope: Launcher only", "Scope: Gameplay only"};
    ImGui::SetNextItemWidth(270.0f * s);
    if (ImGui::Combo("##diag_scope", &scope_idx, k_scopes, 3)) {
        mp4diag::Scope next = (scope_idx == 0) ? mp4diag::Both : (scope_idx == 1) ? mp4diag::Launcher : mp4diag::Gameplay;
        if (next != st->scope) {
            st->scope = next;
            request_refresh(st);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh##diag_refresh", ImVec2(104.0f * s, 0))) {
        request_refresh(st);
    }
    if (st->collect_thread) {
        ImGui::SameLine();
        if (ImGui::Button("Cancel##diag_cancel_col", ImVec2(92.0f * s, 0))) {
            cancel_collect();
        }
    }
    if (st->collect_status[0]) {
        ImGui::SameLine();
        ImVec4 ccol = st->collect_is_error ? ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f)
                    : st->collect_thread   ? ImVec4(212.f/255.f, 155.f/255.f, 248.f/255.f, 1.f)
                                           : ImVec4(101.f/255.f, 216.f/255.f, 171.f/255.f, 1.f);
        ImGui::TextColored(ccol, "%s", st->collect_status);
    }
    if (st->folder_msg[0]) {
        ImVec4 fcol = st->folder_msg_err ? ImVec4(236.f/255.f, 178.f/255.f, 86.f/255.f, 1.f)
                                         : ImVec4(101.f/255.f, 216.f/255.f, 171.f/255.f, 1.f);
        if (font_body) ImGui::PushFont(font_body);
        ImGui::TextColored(fcol, "%s", st->folder_msg);
        if (font_body) ImGui::PopFont();
    }

    // ------------------------------------------------------------------ 1. System Information
    draw_section_hdr(s, font_hdr, "SYSTEM INFORMATION");
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(20.f/255.f, 14.f/255.f, 32.f/255.f, 0.85f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(120.f/255.f, 82.f/255.f, 141.f/255.f, 0.45f));
    ImGui::BeginChild("##diag_sysinfo", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
    if (!st->has_sysinfo) {
        if (font_body) ImGui::PushFont(font_body);
        ImGui::TextDisabled("%s", st->collect_thread ? "Collecting system information..." : "System information unavailable.");
        if (font_body) ImGui::PopFont();
    } else {
        const SysInfoView &v = st->sys;
        auto kv = [&](const char *k, const char *val) {
            ImGui::TextColored(ImVec4(185.f/255.f, 163.f/255.f, 207.f/255.f, 1.f), "%-18s", k);
            ImGui::SameLine();
            if (font_body) ImGui::PushFont(font_body);
            ImGui::TextUnformatted(val);
            if (font_body) ImGui::PopFont();
        };
        char line[320];
        snprintf(line, sizeof line, "MP4ReCOMP %s  |  Renderer: %s  |  Target: Switch 1 v%s", v.program, v.renderer, v.game_target);
        kv("Build", line);
        snprintf(line, sizeof line, "%s (%s)  |  Proton/Wine: Unknown", v.os, v.arch);
        kv("Operating System", line);
        snprintf(line, sizeof line, "%s  |  Cores: %s  |  RAM: %s%s",
                 v.cpu, v.cores, v.ram_mib, strcmp(v.ram_mib, "Unknown") == 0 ? "" : " MiB");
        kv("CPU & Memory", line);
        snprintf(line, sizeof line, "%s (%s)  |  DXGI Driver: %s", v.gpu, v.vendor, v.driver);
        kv("GPU (DXGI)", line);
        snprintf(line, sizeof line, "Dedicated: %s%s  |  Shared: %s%s",
                 v.vram_ded, strcmp(v.vram_ded, "Unknown") == 0 ? "" : " MiB",
                 v.vram_shr, strcmp(v.vram_shr, "Unknown") == 0 ? "" : " MiB");
        kv("Video Memory", line);
        snprintf(line, sizeof line, "AA: %s  |  AF: %s  |  Display: %s  |  HDR: %s  |  Pacing: %s",
                 v.req_aa, v.req_af, v.req_screen, v.req_hdr, v.req_pacing);
        kv("Launcher Settings", line);
        if (font_body) ImGui::PushFont(font_body);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("Note: GPU reflects first DXGI hardware adapter (active Vulkan adapter unknown here). "
                            "Settings are launcher-requested values; runtime overrides appear in per-log events only.");
        ImGui::PopTextWrapPos();
        if (font_body) ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);

    // ------------------------------------------------------------------ 2. Launcher Diagnostics
    draw_category_section(st, s, font_hdr, font_body, mp4diag::Launcher,
                          "LAUNCHER DIAGNOSTICS",
                          "No recognized launcher or preparation logs found yet.",
                          "##diag_ltail", &st->selected_launcher_src);

    // ------------------------------------------------------------------ 3. Gameplay Diagnostics
    draw_category_section(st, s, font_hdr, font_body, mp4diag::Gameplay,
                          "GAMEPLAY DIAGNOSTICS",
                          "No recognized gameplay session logs found yet. Launch the game once to create session logs.",
                          "##diag_gtail", &st->selected_gameplay_src);

    // ------------------------------------------------------------------ 4. Export Diagnostic Report (.zip)
    draw_section_hdr(s, font_hdr, "EXPORT DIAGNOSTIC REPORT (.ZIP)");
    const mp4diag::Snapshot *snap = st->current ? st->current->snap : nullptr;
    if (!snap) {
        if (font_body) ImGui::PushFont(font_body);
        ImGui::TextDisabled("Refresh diagnostics to inspect and export a local .zip report.");
        if (font_body) ImGui::PopFont();
    } else {
        unsigned n_trunc = 0, n_withheld = 0, n_failed = 0;
        for (unsigned i = 0; i < snap->ns; ++i) {
            if (strcmp(snap->sources[i].status, "truncated") == 0) ++n_trunc;
            else if (strcmp(snap->sources[i].status, "withheld") == 0) ++n_withheld;
            else if (strcmp(snap->sources[i].status, "failed") == 0) ++n_failed;
        }
        if (snap->limited || n_trunc || n_withheld || n_failed) {
            if (font_body) ImGui::PushFont(font_body);
            ImGui::TextColored(ImVec4(236.f/255.f, 178.f/255.f, 86.f/255.f, 1.f),
                               "Snapshot notice: %s%u truncated, %u withheld, %u failed (bounded to last 2 MiB & recognized ASCII events).",
                               snap->limited ? "discovery capped; " : "", n_trunc, n_withheld, n_failed);
            if (font_body) ImGui::PopFont();
        }

        if (st->selected_member < 0 || (unsigned)st->selected_member >= snap->count) {
            st->selected_member = 0;
            st->preview_page = 0;
        }

        // Two-column review browser: complete member list left, literal paged preview right
        float avail_w = ImGui::GetContentRegionAvail().x;
        float list_w = fminf(240.0f * s, avail_w * 0.36f);
        float box_h = 205.0f * s;

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(14.f/255.f, 10.f/255.f, 22.f/255.f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(120.f/255.f, 82.f/255.f, 141.f/255.f, 0.45f));
        ImGui::BeginChild("##diag_members", ImVec2(list_w, box_h), ImGuiChildFlags_Borders);
        if (font_body) ImGui::PushFont(font_body);
        for (unsigned i = 0; i < snap->count; ++i) {
            const mp4diag::Member &m = snap->members[i];
            char szbuf[24], lbl[112];
            fmt_bytes(m.size, szbuf, sizeof szbuf);
            snprintf(lbl, sizeof lbl, "%s (%s)", m.name, szbuf);
            ImGui::PushID((int)i);
            if (ImGui::Selectable(lbl, st->selected_member == (int)i)) {
                if (st->selected_member != (int)i) {
                    st->selected_member = (int)i;
                    st->preview_page = 0;
                }
            }
            ImGui::PopID();
        }
        if (font_body) ImGui::PopFont();
        ImGui::EndChild();

        ImGui::SameLine();
        ImGui::BeginChild("##diag_preview", ImVec2(0, box_h), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        if (snap->count > 0) {
            const mp4diag::Member &m = snap->members[st->selected_member];
            static const unsigned kPageBytes = 8192;
            unsigned pages = (m.size + kPageBytes - 1) / kPageBytes;
            if (!pages) pages = 1;
            if (st->preview_page >= pages) st->preview_page = pages - 1;

            char szbuf[24];
            fmt_bytes(m.size, szbuf, sizeof szbuf);
            ImGui::TextColored(ImVec4(198.f/255.f, 152.f/255.f, 248.f/255.f, 1.f),
                               "%s  |  %s  |  CRC32 %08x", m.name, szbuf, m.crc);
            if (pages > 1) {
                ImGui::SameLine();
                ImGui::BeginDisabled(st->preview_page == 0);
                if (ImGui::SmallButton("Prev##diag_prev")) st->preview_page--;
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::TextDisabled("Page %u/%u", st->preview_page + 1, pages);
                ImGui::SameLine();
                ImGui::BeginDisabled(st->preview_page + 1 >= pages);
                if (ImGui::SmallButton("Next##diag_next")) st->preview_page++;
                ImGui::EndDisabled();
            }
            ImGui::Separator();
            unsigned off = st->preview_page * kPageBytes;
            unsigned take = m.size - off;
            if (take > kPageBytes) take = kPageBytes;
            if (font_body) ImGui::PushFont(font_body);
            ImGui::TextUnformatted(m.bytes + off, m.bytes + off + take);
            if (font_body) ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);

        ImGui::Dummy(ImVec2(0, 4.0f * s));
        ImGui::Checkbox("I have reviewed the files in this snapshot before exporting.##diag_rev", &st->reviewed);

        bool can_export = st->reviewed && !st->collect_thread && !st->export_thread;
        ImGui::BeginDisabled(!can_export);
        if (ImGui::Button("Export Report (.zip)...##diag_export", ImVec2(210.0f * s, 34.0f * s))) {
            SDL_ShowOpenFolderDialog(picked_export_folder_cb, nullptr, win, nullptr, false);
        }
        ImGui::EndDisabled();

        if (st->export_thread) {
            ImGui::SameLine();
            if (ImGui::Button("Cancel Export##diag_cancel_exp", ImVec2(140.0f * s, 34.0f * s))) {
                if (st->export_job) InterlockedExchange(&st->export_job->ctrl.cancel, 1);
            }
        }
        if (st->export_ok && st->export_folder_w[0] && !st->export_thread) {
            ImGui::SameLine();
            if (ImGui::Button("Open Report Folder##diag_open_rep", ImVec2(180.0f * s, 34.0f * s))) {
                action_open_export_folder(st);
            }
        }
        if (st->export_status[0]) {
            ImVec4 ecol = st->export_ok     ? ImVec4(101.f/255.f, 216.f/255.f, 171.f/255.f, 1.f)
                        : st->export_thread ? ImVec4(212.f/255.f, 155.f/255.f, 248.f/255.f, 1.f)
                                            : ImVec4(240.f/255.f, 107.f/255.f, 122.f/255.f, 1.f);
            if (font_body) ImGui::PushFont(font_body);
            ImGui::TextColored(ecol, "%s", st->export_status);
            if (st->export_ok && st->export_path_utf8[0]) {
                ImGui::TextDisabled("Saved to:");
                ImGui::SameLine();
                ImGui::TextUnformatted(st->export_path_utf8);
            }
            if (font_body) ImGui::PopFont();
        }
    }

    // ------------------------------------------------------------------ 5. Report a Bug (opens the issue page; nothing is uploaded)
    draw_section_hdr(s, font_hdr, "REPORT A BUG");
    if (ImGui::Button("Report a Bug##diag_bug", ImVec2(170.0f * s, 34.0f * s))) SDL_OpenURL(MP4_REPO_URL "/issues");
    ImGui::SameLine();
    if (font_body) ImGui::PushFont(font_body);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Opens the project's issue page in your browser. Nothing is uploaded: export a report above, read it, then attach it yourself. Never attach game files or keys.");
    ImGui::PopTextWrapPos();
    if (font_body) ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 8.0f * s));
}

} // anonymous namespace
} // namespace mp4diag_ui

static void mp4_diag_ui_on_open(void) { mp4diag_ui::on_open(); }
static void mp4_diag_ui_cancel_collect(void) { mp4diag_ui::cancel_collect(); }
static void mp4_diag_ui_shutdown(void) { mp4diag_ui::shutdown(); }
static void mp4_diag_ui_draw(float s, SDL_Window *win, ImFont *font_hdr, ImFont *font_small) {
    mp4diag_ui::draw(s, win, font_hdr, font_small);
}

#else
static void mp4_diag_ui_on_open(void) {}
static void mp4_diag_ui_cancel_collect(void) {}
static void mp4_diag_ui_shutdown(void) {}
static void mp4_diag_ui_draw(float, SDL_Window *, ImFont *, ImFont *) {}
#endif
