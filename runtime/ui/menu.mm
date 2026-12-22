// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <string>
#include <vector>

#include "imgui.h"
#include "option_rows.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "pad_nav.h"
#include "morphball_ui.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
// runtime/nvn/vulkan/device.c: the command buffer ImGui records into (a secondary one the recorder thread executes in
// the window image's commands, or that buffer itself after the recorder caught up), then handed back
extern "C" void *vk_overlay_begin(void *window_cmd);
extern "C" void vk_overlay_end(void *window_cmd, void *cmd);
extern "C" int vk_hdr_state(void);  // device.c: 0 the display isn't in HDR mode, 1 it is, 2 HDR output on
extern "C" const char *mp4_upscale_effective_name(void);
extern "C" bool mp4_upscale_env_override(void);
extern "C" bool mp4_upscale_needs_restart(int setting_mode);
extern "C" bool mp4_upscale_provider_available(int setting_mode, char *reason, size_t cap);
#endif

extern "C" {
#include "../hle.h"
#include "../settings.h"
#ifdef _WIN32
#include "../nvn/vulkan/ngx_probe.h"  // FEAT-03: DLAA readiness, after Vulkan device initialization
#endif
extern int g_game_is_la;  // runtime/kernel.c: Link's Awakening (its own tabs: randomizer, warp, cheats...)
#include "menu.h"
void input_reset(void);
extern "C" int settings_on_steam_deck(void);  // settings.c
void controls_tab_draw(float scale);  // controls_ui.mm
bool controls_ui_took_back(void);
#include "../input_bind.h"
#include "../paths.h"
}

#define TR(en, pt) UI_TR(en, pt)  // (runtime/settings.h: English, or Portuguese as the start screen's PT | EN)

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_fullscreen_apply{false};
static std::atomic<int> g_last_fullscreen_style{SCREEN_BORDERLESS};
static std::atomic<bool> g_want_resolution_apply{false};
// Published on the SDL main thread, read by the ImGui render thread for Display help text.
static std::atomic<int> g_display_width{1280}, g_display_height{720};

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static std::atomic<bool> g_clear_imgui_input{false};
static float g_pixel_density = 1;

static void menu_clear_queued_input(void) {
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
    g_clear_imgui_input.store(true, std::memory_order_release);
}

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

// A line at the bottom of the screen for a few seconds, from any thread (runtime/hle/framepace.c: 60 fps turned off)
static char g_notice_text[256];
static std::atomic<uint64_t> g_notice_until{0};
extern "C" void menu_notice(const char *text, int seconds) {
    pthread_mutex_lock(&q_lock);
    snprintf(g_notice_text, sizeof g_notice_text, "%s", text);
    pthread_mutex_unlock(&q_lock);
    g_notice_until = SDL_GetTicks() + (uint64_t)seconds * 1000;
}
extern "C" bool menu_notice_peek(char *out, size_t cap) {
    if (!out || !cap || SDL_GetTicks() >= g_notice_until.load()) return false;
    pthread_mutex_lock(&q_lock);
    snprintf(out, cap, "%s", g_notice_text);
    pthread_mutex_unlock(&q_lock);
    return out[0] != 0;
}

bool menu_is_open(void) { return g_open.load(); }
static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
    if (open) {
        // Opening: publish capture first so the game stops reading controls immediately, then reset.
        g_open.store(true, std::memory_order_release);
        input_reset();
        bind_capture_cancel();
        menu_clear_queued_input();
        // Game-specific save editors are not part of MP4ReCOMP.
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    } else {
        // Closing (IN-1): arm per-control suppression while menu capture is still active, then publish close.
        bind_capture_cancel();
        input_reset();
        menu_clear_queued_input();
        g_open.store(false, std::memory_order_release);
        settings_save();
        osk_cancel();
        g_text_busy = false;
    }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}


// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + confirm, back deletes, Start / + OK; buttons as in pad_nav.h) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
static bool capturing() { return g_open.load() || g_kbd.load() == 1; }
// The game's name limit counts characters as the console's keyboard does, in UTF-16 units (a character past U+FFFF
// takes two); the text is UTF-8. Cuts s after max_units of them, only between characters (a character left incomplete
// - a cut inside it, or bytes that are no character - goes too, with the rest), and returns how many units are left.
static int kbd_cut(char *s, int max_units) {
    int units = 0;
    for (unsigned char *p = (unsigned char *)s; *p;) {
        int n = *p < 0x80 ? 1 : *p >= 0xc2 && *p <= 0xdf ? 2 : *p >= 0xe0 && *p <= 0xef ? 3 : *p >= 0xf0 && *p <= 0xf4 ? 4 : 0;
        int i = 1;
        while (i < n && (p[i] & 0xc0) == 0x80) i++;
        if (i == n && n > 2 && ((*p == 0xe0 && p[1] < 0xa0) || (*p == 0xed && p[1] > 0x9f) || (*p == 0xf0 && p[1] < 0x90) ||
                                (*p == 0xf4 && p[1] > 0x8f)))
            n = 0;  // (overlong, a surrogate or past U+10FFFF: the game's UTF-8 conversion refuses those too)
        int u = n == 4 ? 2 : 1;
        if (!n || i < n || units + u > max_units) { *p = 0; break; }
        units += u, p += n;
    }
    return units;
}
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
    if (e->type == SDL_EVENT_GAMEPAD_REMOVED) {
        back_down = start_down = false;  // AUD01-025: no stuck Back+Start chord
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++) (void)ui_pad_key(e->gdevice.which, (Uint8)b, false);
    }
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        // UIX-03: F1 is the dedicated keyboard shortcut for native settings (no duplicate Esc opener).
        // Esc remains shader-prep skip (device.c), KB/M cursor release (input.c), and menu/popup cancel below.
        if (!e->key.repeat && e->key.scancode == SDL_SCANCODE_F1) {
            if (!typing) set_open(!g_open.load());
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            // F11 / Alt+Enter: Windowed <-> last fullscreen style (never cycles all three).
            int next = g_settings.screen_mode == SCREEN_WINDOWED ? g_last_fullscreen_style.load() : SCREEN_WINDOWED;
            if (g_settings.screen_mode != SCREEN_WINDOWED) g_last_fullscreen_style.store(g_settings.screen_mode);
            g_settings.screen_mode = next;
            g_settings.fullscreen = next != SCREEN_WINDOWED;
            g_want_fullscreen_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        if (down && !typing && ((back_down && start_down) || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) {
            // Keep pad_nav's held-button table clear if a button pressed inside the menu is released after close.
            if (!down) (void)ui_pad_key(e->gbutton.which, e->gbutton.button, false);
            return false;
        }
        ImGuiKey k = ui_pad_key(e->gbutton.which, e->gbutton.button, down);  // (confirm / back: pad_nav.h)
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

extern "C" uint32_t g_window_resize_request;  // (test scripts: runtime/hle/input.c "resize")
void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
    bool want_text = capturing();
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
    // Desktop dimensions are per active monitor (multi-monitor and mixed aspect ratios).
    SDL_DisplayID display = SDL_GetDisplayForWindow(w);
    const SDL_DisplayMode *dm = display ? SDL_GetDesktopDisplayMode(display) : NULL;
    int dw = dm && dm->w > 0 ? dm->w : 1280;
    int dh = dm && dm->h > 0 ? dm->h : 720;
    g_display_width.store(dw);
    g_display_height.store(dh);
    static SDL_DisplayID previous_display = 0;
    bool monitor_changed = previous_display && previous_display != display;
    previous_display = display;

    static bool first = true, pending_resize = true;
    bool mode_changed = g_want_fullscreen_apply.exchange(false);
    bool resolution_changed = g_want_resolution_apply.exchange(false);
    int target = g_settings.screen_mode;
    if (target < SCREEN_WINDOWED || target > SCREEN_FULLSCREEN) target = SCREEN_WINDOWED;
    if (target != SCREEN_WINDOWED) g_last_fullscreen_style.store(target);
    bool test_override = getenv("LARECOMP_WINDOW") != NULL;
    // WIN-1: Do not hijack user-dragged windowed position/size on multi-monitor move; only apply windowed
    // resize/centering on startup or explicit screen-mode / resolution changes (fullscreen still adapts on monitor change).
    if (first || mode_changed || resolution_changed) pending_resize = true;
    // Keep mode operations on SDL's main thread. Fullscreen transitions can be async.
    if (!test_override && (first || mode_changed ||
        ((resolution_changed || monitor_changed) && target == SCREEN_FULLSCREEN))) {
        if (target == SCREEN_WINDOWED) {
            // Leave fullscreen first, and ensure the transition finishes before restoring decorations.
            if (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) {
                if (!SDL_SetWindowFullscreen(w, false)) LOG("[screen] leave fullscreen failed: %s\n", SDL_GetError());
                if (!SDL_SyncWindow(w)) LOG("[screen] leave fullscreen sync failed: %s\n", SDL_GetError());
            }
            if (!SDL_SetWindowFullscreenMode(w, NULL))
                LOG("[screen] clear exclusive mode failed: %s\n", SDL_GetError());
            if (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(w);
        } else {
            const SDL_DisplayMode *requested_mode = NULL;
            SDL_DisplayMode exclusive_mode = {};
            if (target == SCREEN_FULLSCREEN) {
                int fw = 1280, fh = 720;
                window_resolution_resolve(g_settings.window_resolution, dw, dh, &fw, &fh);
                bool supported = display && SDL_GetClosestFullscreenDisplayMode(display, fw, fh, 0.0f, true, &exclusive_mode) &&
                                 exclusive_mode.w == fw && exclusive_mode.h == fh;
                if (supported) requested_mode = &exclusive_mode;
                else LOG("[screen] exclusive %dx%d unavailable; using borderless desktop\n", fw, fh);
            }
            if (!SDL_SetWindowFullscreenMode(w, requested_mode)) {
                LOG("[screen] set fullscreen mode failed: %s; borderless fallback\n", SDL_GetError());
                SDL_SetWindowFullscreenMode(w, NULL);
            }
            if (!SDL_SetWindowFullscreen(w, true)) LOG("[screen] enter fullscreen failed: %s\n", SDL_GetError());
        }
        LOG("[screen] selected=%s desktop=%dx%d flags=0x%llx\n",
            target == SCREEN_WINDOWED ? "windowed" : target == SCREEN_BORDERLESS ? "borderless" : "fullscreen",
            dw, dh, (unsigned long long)SDL_GetWindowFlags(w));
    }
    first = false;
    if (!test_override && target == SCREEN_WINDOWED) {
        if (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) {
            // If the WM ignored the previous exit request, don't silently settle in pseudo-fullscreen.
            if (!SDL_SetWindowFullscreen(w, false)) LOG("[screen] fullscreen exit retry failed: %s\n", SDL_GetError());
            pending_resize = true;
        } else {
            if ((SDL_GetWindowFlags(w) & SDL_WINDOW_BORDERLESS) || mode_changed || pending_resize) {
                if (!SDL_SetWindowBordered(w, true)) LOG("[screen] restore titlebar failed: %s\n", SDL_GetError());
            }
            // Respect user-initiated maximize. Restore only for an explicit resize/mode request.
            if (pending_resize && (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED)) SDL_RestoreWindow(w);
            if (pending_resize) {
                SDL_Rect usable = {0, 0, dw, dh};
                if (display) SDL_GetDisplayUsableBounds(display, &usable);
                int rw = 1280, rh = 720;
                int effective = window_resolution_windowed(g_settings.window_resolution, dw, dh,
                                                           usable.w, usable.h, &rw, &rh);
                if (!SDL_SetWindowSize(w, rw, rh)) {
                    LOG("[screen] window resize failed: %s\n", SDL_GetError());
                } else {
                    int cx = display ? SDL_WINDOWPOS_CENTERED_DISPLAY(display) : SDL_WINDOWPOS_CENTERED;
                    int cy = display ? SDL_WINDOWPOS_CENTERED_DISPLAY(display) : SDL_WINDOWPOS_CENTERED;
                    SDL_SetWindowPosition(w, cx, cy);
                    int actual_w = 0, actual_h = 0, pixel_w = 0, pixel_h = 0;
                    SDL_GetWindowSize(w, &actual_w, &actual_h);
                    SDL_GetWindowSizeInPixels(w, &pixel_w, &pixel_h);
                    LOG("[resolution] windowed desktop=%dx%d usable=%dx%d selected=%s effective=%s "
                        "size=%dx%d actual=%dx%d drawable=%dx%d bordered=%d fullscreen=%d\n",
                        dw, dh, usable.w, usable.h, window_resolution_ini_name(g_settings.window_resolution),
                        window_resolution_ini_name(effective), rw, rh, actual_w, actual_h, pixel_w, pixel_h,
                        !(SDL_GetWindowFlags(w) & SDL_WINDOW_BORDERLESS), !!(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN));
                    pending_resize = false;
                }
            }
        }
    }
    // Scripted resize tests keep their own independent request path.
    if (uint32_t r = __atomic_exchange_n(&g_window_resize_request, 0u, __ATOMIC_RELAXED))
        SDL_SetWindowSize(w, (int)(r >> 16), (int)(r & 0xffff));
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // UIX 2.0 Exo 2 SemiBold + Science Gothic Bold
static ImFont *g_menu_font_body, *g_menu_font_nav;  // DIAG-01B.1: Exo 2 Regular body + Science Gothic Medium tabs
static uint64_t g_menu_space_tex, g_menu_orb_tex, g_menu_orb_emi_tex, g_menu_orb_bloom_tex, g_menu_helmet_tex;
static int g_menu_space_w, g_menu_space_h;
extern uint64_t launcher_load_art_rgba(const char *const *rels, int count, int *out_w, int *out_h);
extern void launcher_load_morphball_set(uint64_t *out_base, uint64_t *out_emi, uint64_t *out_bloom, int *out_w, int *out_h);
extern bool launcher_reduced_motion(void);
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
static bool g_page_fresh_seen;  // (focus_check: the menu opened)
static bool g_page_fresh;  // the page shown hasn't been entered yet: the first Down goes to its first enabled row
static bool g_page_focus_next;  // (that page has no option rows: its first control takes the cursor next frame)
static int g_shown_tab = -1000;  // the page drawn last (its id)
void menu_tabs_focus(bool first_tab) {
    g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0, g_page_fresh = g_page_fresh_seen = true;
}
int g_tab_request_ext = -1;
extern "C" int g_start_screen;  // runtime/hle/warp.c: the start screen is up

// Original menu base. The F1 and launcher Settings menus receive scoped Metro Nuit colors below.
static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 18; s.FrameRounding = 10; s.GrabRounding = 10; s.TabRounding = 10; s.ChildRounding = 14;
    s.PopupRounding = 14;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 1; s.PopupBorderSize = 1; s.ScrollbarSize = 16; s.TabBarBorderSize = 1;
    ImVec4 *c = s.Colors;
    // MP4-UI-01: "gold" is now the kit violet
    ImVec4 gold(0.733f, 0.486f, 0.98f, 1), gold_dim(0.46f, 0.30f, 0.62f, 1), glass(1, 1, 1, 0.07f), glass_hi(1, 1, 1, 0.13f);
    c[ImGuiCol_WindowBg] = ImVec4(0.043f, 0.043f, 0.067f, 0.95f);
    c[ImGuiCol_ChildBg] = ImVec4(0.067f, 0.059f, 0.086f, 0.80f);
    c[ImGuiCol_PopupBg] = ImVec4(0.067f, 0.059f, 0.086f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_Text] = ImVec4(0.984f, 0.969f, 0.992f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.588f, 0.545f, 0.604f, 1);
    c[ImGuiCol_FrameBg] = glass;
    c[ImGuiCol_FrameBgHovered] = glass_hi;
    c[ImGuiCol_FrameBgActive] = ImVec4(0.733f, 0.486f, 0.98f, 0.25f);
    c[ImGuiCol_Button] = glass;
    c[ImGuiCol_ButtonHovered] = ImVec4(0.733f, 0.486f, 0.98f, 0.30f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.733f, 0.486f, 0.98f, 0.50f);
    c[ImGuiCol_Header] = glass_hi;
    c[ImGuiCol_HeaderHovered] = ImVec4(0.733f, 0.486f, 0.98f, 0.22f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.733f, 0.486f, 0.98f, 0.38f);
    c[ImGuiCol_Tab] = ImVec4(1, 1, 1, 0.04f);
    c[ImGuiCol_TabHovered] = ImVec4(1, 1, 1, 0.12f);
    c[ImGuiCol_TabSelected] = ImVec4(0.733f, 0.486f, 0.98f, 0.20f);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_Tab];
    c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
    c[ImGuiCol_CheckMark] = gold;
    c[ImGuiCol_SliderGrab] = gold_dim;
    c[ImGuiCol_SliderGrabActive] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_TableHeaderBg] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, 0.14f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
}


#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    // UIX 2.0: Exo 2 SemiBold (30 px baked) for body/rows/overlays and Science Gothic Bold (48 px baked)
    // for headings/titles — exact 1:1 match with the Launcher typography. Legacy system/DejaVu fonts are
    // loaded only as a fallback if the UIX 2.0 font files are missing.
    char f_ui[1024] = {0}, f_disp[1024] = {0}, f_body[1024] = {0}, f_nav[1024] = {0};
    if (const char *f = getenv("LARECOMP_MENU_FONT")) {
        strlcpy(f_ui, f, sizeof f_ui);
        strlcpy(f_disp, f, sizeof f_disp);
    } else {
        if (!rt_resource("Exo2-SemiBold.ttf", "third_party/fonts/Exo2/Exo2-SemiBold.ttf", f_ui, sizeof f_ui))
            rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", f_ui, sizeof f_ui);
        rt_resource("Exo2-Regular.ttf", "third_party/fonts/Exo2/Exo2-Regular.ttf", f_body, sizeof f_body);
        if (!rt_resource("ScienceGothic-Bold.ttf", "third_party/fonts/ScienceGothic/ScienceGothic-Bold.ttf", f_disp, sizeof f_disp))
            strlcpy(f_disp, f_ui, sizeof f_disp);
        if (!rt_resource("ScienceGothic-Medium.ttf", "third_party/fonts/ScienceGothic/ScienceGothic-Medium.ttf", f_nav, sizeof f_nav))
            strlcpy(f_nav, f_disp, sizeof f_nav);
    }
    static const ImWchar menu_ranges[] = {0x20, 0xFF, 0x2014, 0x2014, 0x2022, 0x2022, 0x2026, 0x2026,
                                          0x2039, 0x203A, 0x2192, 0x2192, 0x2197, 0x2197, 0x25B6, 0x25B8, 0x2713, 0x2713, 0};
    if (f_ui[0]) {
        bool is_baloo = strstr(f_ui, "Baloo2") != NULL;
        g_menu_font = io.Fonts->AddFontFromFileTTF(f_ui, is_baloo ? 36.0f : 30.0f, &cfg, menu_ranges);
    }
    if (f_disp[0]) {
        bool is_baloo = strstr(f_disp, "Baloo2") != NULL;
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(f_disp, is_baloo ? 64.0f : 48.0f, &cfg, menu_ranges);
    }
    if (f_body[0]) g_menu_font_body = io.Fonts->AddFontFromFileTTF(f_body, 30.0f, &cfg, menu_ranges);
    if (f_nav[0] && strstr(f_nav, "ScienceGothic") != NULL)
        g_menu_font_nav = io.Fonts->AddFontFromFileTTF(f_nav, 30.0f, &cfg, menu_ranges);
    if (g_menu_font) g_font = g_menu_font;
    if (g_menu_font_big) g_font_big = g_menu_font_big;
    if (!g_font || !g_font_big) {
        char dejavu[1024];  // fallback if UIX 2.0 fonts are missing
        const char *bundled = rt_resource("DejaVuSans.ttf", "third_party/fonts/DejaVu/DejaVuSans.ttf", dejavu, sizeof dejavu) ? dejavu : NULL;
        const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                               "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                               "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", bundled};
        for (const char *p : paths) {
            if (!p) continue;
            if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
            else continue;
            if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 30, &cfg);
            if (g_font && !g_font_big) { ImFontConfig b = cfg; b.FontNo = 0; g_font_big = io.Fonts->AddFontFromFileTTF(p, 48, &b); }
        }
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font) g_menu_font = g_font;
    if (!g_menu_font_big) g_menu_font_big = g_font_big;
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
    static const char *space_names[] = {"space.jpg", "space.png"};
    g_menu_space_tex = launcher_load_art_rgba(space_names, 2, &g_menu_space_w, &g_menu_space_h);
    static const char *helmet_names[] = {"icons/helmet-transparent.png", "helmet-transparent.png"};
    g_menu_helmet_tex = launcher_load_art_rgba(helmet_names, 2, NULL, NULL);
    launcher_load_morphball_set(&g_menu_orb_tex, &g_menu_orb_emi_tex, &g_menu_orb_bloom_tex, NULL, NULL);
#endif
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        }
    }
}

static bool menu_la_tabs = true;  // tabs_body: Link's Awakening's tabs and rows are shown (false: ZA Recomp's own set)
extern "C" bool menu_la_rows(void) { return menu_la_tabs; }  // (runtime/ui/controls_ui.mm)
extern "C" void renderer_get_scale(float *sx, float *sy);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" double output_scale_dynamic_factor(void);

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    bool changed = false, restart_note = false, live_note = false;
    opt_begin("##video", scale);
    opt_section("Display");
    // Screen mode and output resolution are staged. Selecting a choice cannot resize or
    // switch displays until Apply is pressed. Cancel or leaving Video discards staging; Defaults stages only.
    static int pending_screen = -1, pending_resolution = -1;
    static bool display_pending_edits = false;
    static int last_video_frame = -10;
    int cur_frame = ImGui::GetFrameCount();
    if (cur_frame - last_video_frame > 1) {
        // Leaving Video or closing the menu discards unconfirmed staged display changes (never silently applied).
        display_pending_edits = false;
        pending_screen = g_settings.screen_mode;
        pending_resolution = g_settings.window_resolution;
    }
    last_video_frame = cur_frame;
    if (pending_screen < 0 || (!display_pending_edits &&
        (pending_screen != g_settings.screen_mode || pending_resolution != g_settings.window_resolution))) {
        pending_screen = g_settings.screen_mode;
        pending_resolution = g_settings.window_resolution;
    }
    const char *screen_modes[] = {"Windowed", "Borderless Windowed", "Fullscreen"};
    int screen = pending_screen;
    if (opt_choice("Screen Mode", &screen, screen_modes, 3, SCREEN_WINDOWED,
                   "Windowed: decorated and resizable. Borderless Windowed: desktop-sized with no display mode change. "
                   "Fullscreen: exclusive resolution when available; otherwise borderless.\n\n"
                   "Changes take effect only after Apply. F11 / Alt+Enter toggles Windowed and your last fullscreen style.")) {
        pending_screen = screen;
        display_pending_edits = (pending_screen != g_settings.screen_mode ||
                                 pending_resolution != g_settings.window_resolution);
        if (display_pending_edits) menu_notice("Display change staged — press Apply display changes", 4);
    }
    {
        const char *resolutions[] = {
            "Auto", "720p (1280 x 720)", "900p (1600 x 900)", "1080p (1920 x 1080)",
            "1200p (1920 x 1200, 16:10)", "1440p (2560 x 1440)"
        };
        int choice = pending_resolution;
        if (choice < 0 || choice >= WINDOW_RES_COUNT) choice = WINDOW_RES_AUTO;
        int dw = g_display_width.load(), dh = g_display_height.load();
        int effective_w = 1280, effective_h = 720;
        int effective = window_resolution_resolve(choice, dw, dh, &effective_w, &effective_h);
        char description[640];
        snprintf(description, sizeof description,
                 "Windowed Auto starts at 720p and remains resizable. Manual window sizes fit within the usable desktop "
                 "so the titlebar stays accessible. Fullscreen Auto chooses up to 1440p. Borderless Windowed uses the "
                 "monitor's desktop mode.\n\n"
                 "Changes require Apply. Internal rendering resolution is configured separately below.\n\n"
                 "Monitor: %dx%d  |  Fullscreen preset: %dx%d%s",
                 dw, dh, effective_w, effective_h,
                 choice != WINDOW_RES_AUTO && choice != effective ? " (fallback)" : "");
        if (opt_choice("Resolution", &choice, resolutions, WINDOW_RES_COUNT, WINDOW_RES_AUTO, description)) {
            pending_resolution = choice;
            display_pending_edits = (pending_screen != g_settings.screen_mode ||
                                     pending_resolution != g_settings.window_resolution);
            if (display_pending_edits) menu_notice("Resolution staged — press Apply display changes", 4);
        }
    }
    if (display_pending_edits) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(ImVec4(236.f/255.f, 178.f/255.f, 86.f/255.f, 1.f),
                           "Unsaved display changes — press Apply to activate, or Cancel to discard.");
        ImGui::PopTextWrapPos();
        if (opt_button("Apply display changes", "Apply the selected Screen Mode and Resolution together.")) {
            bool mode_changed = pending_screen != g_settings.screen_mode;
            bool resolution_changed = pending_resolution != g_settings.window_resolution;
            g_settings.screen_mode = pending_screen;
            g_settings.fullscreen = pending_screen != SCREEN_WINDOWED;
            g_settings.window_resolution = pending_resolution;
            if (pending_screen != SCREEN_WINDOWED) g_last_fullscreen_style.store(pending_screen);
            if (mode_changed) g_want_fullscreen_apply.store(true);
            if (resolution_changed) g_want_resolution_apply.store(true);
            display_pending_edits = false;
            changed = true;
            menu_notice("Display settings applied", 4);
        }
        if (opt_button("Cancel display changes", "Discard un-applied choices. Does not change the current window.")) {
            pending_screen = g_settings.screen_mode;
            pending_resolution = g_settings.window_resolution;
            display_pending_edits = false;
            menu_notice("Display changes canceled", 4);
        }
    }
    if (opt_button("Restore display defaults", "Stage Windowed + Auto. Press Apply display changes to activate.")) {
        pending_screen = SCREEN_WINDOWED;
        pending_resolution = WINDOW_RES_AUTO;
        display_pending_edits = (pending_screen != g_settings.screen_mode ||
                                 pending_resolution != g_settings.window_resolution);
        menu_notice(display_pending_edits ? "Display defaults staged — press Apply display changes"
                                          : "Display is already at default (Windowed / Auto)", 4);
    }
    if (opt_toggle("Show FPS", &g_settings.show_fps, false,
                   "Shows the live frame rate counter in the top-right corner during gameplay.")) {
        changed = true; live_note = true;
    }
#ifndef __APPLE__
    {   // Frame pacing (runtime/nvn/vulkan/device.c present_mode): recreates swapchain immediately
        int fp = g_settings.present_fifo ? 1 : 0;
        const char *fps_[] = {"Standard (Mailbox)", "Smooth (FIFO VSync)"};
        if (opt_choice("Frame pacing", &fp, fps_, 2, 0,
                       "Metroid Prime 4 runs natively at 60 FPS. Smooth (FIFO VSync) waits for every display refresh to "
                       "keep frame delivery steady. Standard (Mailbox) displays the latest completed frame on each "
                       "refresh for lower latency when the desktop is busy. Applies immediately.")) {
            g_settings.present_fifo = fp == 1;
            changed = true; live_note = true;
        }
    }
    {   // HDR output (runtime/nvn/vulkan/device.c create_swapchain, exec.c vk_hdr_encode): applies immediately
        bool avail = vk_hdr_state() > 0;
        if (opt_toggle("HDR", &g_settings.hdr, false,
                       avail ? "For HDR displays: bright highlights (lights, visor glow, sky) reach up to the peak "
                               "brightness below while menus and HUD stay at the UI brightness. Applies immediately."
                             : "Requires an HDR display with Use HDR enabled in Windows (Settings > System > Display).")) {
            changed = true; live_note = true;
        }
        if (g_settings.hdr) {
            static const int peaks[] = {400, 600, 800, 1000, 1500}, papers[] = {100, 150, 200, 250, 300};
            static const char *const peak_names[] = {"400 nits", "600 nits", "800 nits", "1000 nits", "1500 nits"};
            static const char *const paper_names[] = {"100 nits", "150 nits", "200 nits", "250 nits", "300 nits"};
            int pk = 0, pw = 0;
            for (int i = 0; i < 5; i++) {
                if (abs(peaks[i] - g_settings.hdr_peak) < abs(peaks[pk] - g_settings.hdr_peak)) pk = i;
                if (abs(papers[i] - g_settings.hdr_paper) < abs(papers[pw] - g_settings.hdr_paper)) pw = i;
            }
            if (opt_choice("HDR peak brightness", &pk, peak_names, 5, 1,
                           "Maximum brightness for HDR highlights. Match your display's HDR rating (e.g. DisplayHDR 600 = 600 nits).")) {
                g_settings.hdr_peak = peaks[pk];
                changed = true; live_note = true;
            }
            if (opt_choice("HDR UI brightness", &pw, paper_names, 5, 2,
                           "White level for the HUD, menus, and diffuse scene brightness (\"paper white\").")) {
                g_settings.hdr_paper = papers[pw];
                changed = true; live_note = true;
            }
        }
    }
#endif

    opt_section("Rendering");
#ifndef __APPLE__
    {   // MP4 PERF2-09/10 1x temporal anti-aliasing (mp4_upscale.c): Native (default) / DLAA / AMD FSR 2 / AMD FSR 3.1
        static const char *const taa_names[MP4_TAA_COUNT] = {
            "Native (Off)", "DLAA (1x)", "AMD FSR 2 (1x)", "AMD FSR 3.1 (1x)"
        };
        // REL-01C: DLAA can't be chosen until its optional module is installed. Saved from before, the choice is kept and
        // Native is shown and runs (mp4_upscale_boot_kind).
        char dlaa_why[160] = "";
        const bool dlaa_locked = !mp4_upscale_provider_available(MP4_TAA_DLAA, dlaa_why, sizeof dlaa_why);
        const bool dlaa_kept = dlaa_locked && g_settings.mp4_upscale == MP4_TAA_DLAA;
        int cur = g_settings.mp4_upscale;
        if (cur < 0 || cur >= MP4_TAA_COUNT || dlaa_kept) cur = MP4_TAA_NATIVE;
        const int shown = cur;
        const char *mode_desc =
            cur == MP4_TAA_DLAA  ? "DLAA (1x): AI temporal anti-aliasing at 1x native render resolution on the HDR scene. "
                                   "Requires an RTX graphics card and the optional DLAA module." :
            cur == MP4_TAA_FSR2  ? "AMD FSR 2 (1x): built-in temporal anti-aliasing at 1x native render resolution on the HDR scene. "
                                   "Works on any Vulkan GPU with no extra DLLs and toggles live." :
            cur == MP4_TAA_FSR31 ? "AMD FSR 3.1 (1x): temporal anti-aliasing at 1x native render resolution (uses FSR 4 where AMD's runtime "
                                   "supports it). Requires Vulkan 1.3 and AMD FidelityFX Vulkan DLLs next to mp4recomp.exe." :
                                   "Native (Off): the game's original 3D render pass without external temporal anti-aliasing (default and fallback).";
        char avail_why[160] = "";
        bool avail = mp4_upscale_provider_available(cur, avail_why, sizeof avail_why);
        char status_line[240] = "";
        if (mp4_upscale_env_override()) {
            snprintf(status_line, sizeof status_line,
                     "Override active: MP4_UPSCALE environment variable controls this session (running %s).",
                     mp4_upscale_effective_name());
        } else if (dlaa_kept) {
            snprintf(status_line, sizeof status_line,
                     "DLAA (1x) is your saved choice, but it can't run on this install yet, so Native runs. %s", dlaa_why);
        } else if (!avail) {
            snprintf(status_line, sizeof status_line,
                     "Unavailable on this install: %s Falls back to Native.", avail_why);
        } else if (mp4_upscale_needs_restart(cur)) {
            snprintf(status_line, sizeof status_line,
                     "Restart MP4ReCOMP to enable startup Vulkan extensions for this mode (currently running %s).",
                     mp4_upscale_effective_name());
        } else {
            snprintf(status_line, sizeof status_line, "Active mode: %s.", mp4_upscale_effective_name());
        }
        char full_desc[900];
        snprintf(full_desc, sizeof full_desc,
                 "In-scene 1x temporal anti-aliasing only (no lower-resolution performance upscaling in this build). "
                 "Native is the default and automatic fallback.\n\n%s\n\n%s",
                 mode_desc, status_line);
        if (opt_choice("Temporal AA (1x)", &cur, taa_names, MP4_TAA_COUNT, MP4_TAA_NATIVE, full_desc)) {
            if (dlaa_locked && cur == MP4_TAA_DLAA)  // (past the locked choice, the way the player was going)
                cur = shown == MP4_TAA_NATIVE ? MP4_TAA_FSR2 : MP4_TAA_NATIVE;
            g_settings.mp4_upscale = cur;
            changed = true;
            if (!mp4_upscale_env_override() && mp4_upscale_needs_restart(cur))
                restart_note = true;
            else
                live_note = true;
        }
        if (!mp4_upscale_env_override() && avail && !dlaa_kept && mp4_upscale_needs_restart(cur)) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(ImVec4(236.f/255.f, 178.f/255.f, 86.f/255.f, 1.f),
                               "Restart required: saved for next launch (running %s this session).",
                               mp4_upscale_effective_name());
            ImGui::PopTextWrapPos();
        }
        if (dlaa_locked) {  // the choice itself, dimmed, and in the start screen the way to its setup
            const bool no_module = strstr(dlaa_why, "module") != NULL;  // (else: not an NVIDIA card)
            opt_indent(1);
            opt_disable_next();
            opt_action("DLAA (1x)", !no_module ? "Not available" : dlaa_kept ? "Saved, not installed" : "Not installed",
                       dlaa_why);
            if (dlaa_kept) {
                ImGui::PushTextWrapPos(0);
                ImGui::TextDisabled("Your choice is kept. Native runs until DLAA can.");
                ImGui::PopTextWrapPos();
            }
            if (no_module && g_start_screen &&
                opt_button("Set up DLAA...", "Opens the setup of the optional DLAA module: what is downloaded, and "
                                                    "NVIDIA's license to read and accept. The game isn't prepared again."))
                g_tab_request_ext = MENU_REQUEST_DLAA_SETUP;  // (runtime/ui/dlaa_ui.h takes it, this same frame)
            opt_indent(-1);
        }
        if (cur == MP4_TAA_FSR2 || cur == MP4_TAA_FSR31) {
            static const int spcts[5] = {0, 25, 50, 75, 100};
            static const char *const slbls[5] = {"Off", "25%", "50%", "75%", "100%"};
            int si = 0;
            for (int i = 1; i < 5; i++)
                if (abs(spcts[i] - g_settings.mp4_fsr_sharpness) < abs(spcts[si] - g_settings.mp4_fsr_sharpness)) si = i;
            if (opt_choice("FSR sharpening", &si, slbls, 5, 0,
                           "Optional FidelityFX contrast-adaptive sharpening inside the 1x FSR 2 / FSR 3.1 pass. "
                           "Default is Off. Applies immediately.")) {
                g_settings.mp4_fsr_sharpness = spcts[si];
                changed = true; live_note = true;
            }
        }
    }
#endif
    {   // Adjustable anisotropic filtering (runtime/nvn/vulkan/textures.c vk_sampler_settings): applies live
        static const int af_vals[5] = {0, 2, 4, 8, 16};
        static const char *const af_names[5] = {"Game Default", "2x", "4x", "8x", "16x"};
        int ai = 0;
        for (int i = 1; i < 5; i++)
            if (abs(af_vals[i] - g_settings.aniso_level) < abs(af_vals[ai] - g_settings.aniso_level)) ai = i;
        if (opt_choice("Anisotropic filtering", &ai, af_names, 5, 0,
                       "Improves texture sharpness on floors, corridors, and surfaces viewed at grazing angles, "
                       "using trilinear mip filtering. Applies immediately. Game Default preserves the game's original "
                       "sampler settings.")) {
            g_settings.aniso_level = af_vals[ai];
            g_settings.aniso16 = (af_vals[ai] >= 16);
            changed = true; live_note = true;
        }
    }
    // Internal rendering resolution (runtime/nvn/output_scale.c)
    const char *res[] = {"25%", "50%", "75%", "Match display", "Dynamic", "1x",
                         "1.5x (experimental)", "2x", "3x", "4x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC, 1, RES_X15, 2, 3, 4};
    enum { RES_MATCH_AT = 3 };
    enum { NRES = sizeof res_mode / sizeof res_mode[0] };
    {
        int ri = RES_MATCH_AT, rdef = RES_MATCH_AT;
        for (int i = 0; i < NRES; i++) {
            if (res_mode[i] == g_settings.res_mode) ri = i;
            if (res_mode[i] == g_default_res_mode) rdef = i;
        }
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        char d[640];
        int n = snprintf(d, sizeof d,
                         "Controls the internal render target scale. Match display matches your window size. "
                         "1x-4x multiplies the Switch's 1080p base resolution%s. 75%% / 50%% / 25%% scales below "
                         "the window for lighter GPU load. Dynamic adjusts scale automatically under GPU load.\n\n"
                         "Current target scale: %.0f x %.0f.",
                         g_gpu_integrated ? " (1x: 720p on this GPU)" : "", 1920.0 * sx, 1080.0 * sy);
        if (g_settings.res_mode == RES_DYNAMIC)
            snprintf(d + n, sizeof d - n, " Dynamic factor: %.0f%%.", output_scale_dynamic_factor() * 100);
        if (opt_choice("Internal resolution", &ri, res, NRES, rdef, d, false)) {
            g_settings.res_mode = res_mode[ri];
            g_settings.res_auto = false;
            changed = true; live_note = true;
        }
    }
    {   // Spatial output upscaler when Internal resolution renders smaller than the window (exec.c post_process)
#ifdef __APPLE__
        const char *ups[] = {"Bilinear", "MetalFX"};
        const char *ud = "Spatial output scaling when Internal resolution is below your window size. "
                         "MetalFX is sharper; Bilinear is soft.";
#else
        const char *ups[] = {"Bilinear", "AMD FSR 1"};
        const char *ud = "Spatial output scaling to the window when Internal resolution is below your window size. "
                         "AMD FSR 1 uses edge-aware spatial scaling; Bilinear is soft. Separate from 1x Temporal anti-aliasing above.";
#endif
        int ui = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : 1;
        char udm[700];
        if (g_settings.res_mode == RES_MATCH) {
            snprintf(udm, sizeof udm, "%s\n\nNot used at Match display: internal resolution already matches the window.", ud);
            ud = udm;
            opt_disable_next();
        }
        if (opt_choice("Output upscaler", &ui, ups, 2, g_default_upscaler == UPSCALE_BILINEAR ? 0 : 1, ud)) {
            g_settings.upscaler = ui ? UPSCALE_SHARP : UPSCALE_BILINEAR;
            g_settings.upscaler_auto = false;
            changed = true; live_note = true;
        }
    }
    {
        const char *aa[] = {"Off", "SMAA"};
        if (opt_choice("Post anti-aliasing", &g_settings.antialias, aa, 2, AA_OFF,
                       "Post-process edge smoothing (SMAA) applied before window output. "
                       "Typically left Off when using 1x Temporal anti-aliasing (DLAA / FSR 2 / FSR 3.1).")) {
            changed = true; live_note = true;
        }
    }
#ifndef __APPLE__
    {   // Output RCAS sharpening (runtime/nvn/vulkan/exec.c post_process)
        const char *sh[] = {"Auto", "Off", "Low", "Medium", "High"};
        if (opt_choice("Output sharpening", &g_settings.sharpen, sh, SHARPEN_N, SHARPEN_AUTO,
                       "Contrast-adaptive sharpening (RCAS) applied at window output. "
                       "Auto applies only after Output upscaler (AMD FSR 1); Off disables it; "
                       "Low / Medium / High always sharpen.")) {
            changed = true; live_note = true;
        }
    }
    {   // Compatibility (settings.h GPU_*): Vulkan driver/stability switches; apply from the next start
        opt_section("Compatibility");
        const char *aoo[] = {"Auto", "On", "Off"};
        static const char *const what[GPU_COMPAT_N] = {
            "Dynamic vertex input",
            "CPU / GPU overlap",
            "Straight-line shaders",
            "Skinning mirror",
            "Robust GPU access",
            "Early texture uploads",
            "Prepare shaders at start",
            "Page tracking outside the window",
            "Vulkan recorder thread"};
        for (int i = 0; i < GPU_COMPAT_N; i++) {
            const bool stability = i == GPU_OVERLAP || i == GPU_RECORDER;
            const char *desc = i == GPU_OVERLAP
                ? "Stability default: Off. Keeps CPU and GPU frame submissions tightly synchronized to avoid driver "
                  "faults on transitions. Applies on next restart (LARECOMP_GPU_OVERLAP overrides)."
                : i == GPU_RECORDER
                ? "Stability default: Off. Records Vulkan commands directly on the render thread instead of a separate "
                  "recorder thread for maximum stability. Applies on next restart (LARECOMP_VK_RECORDER overrides)."
                : "Troubleshooting switch for graphics driver crashes or GPU page faults: toggle off one at a time "
                  "if diagnosing a driver issue. Auto uses the recommended default for your GPU. Applies on next restart.";
            if (opt_choice(what[i], &g_settings.gpu_compat[i], aoo, 3,
                           stability ? GPU_OFF : GPU_AUTO, desc)) {
                changed = true; restart_note = true;
            }
        }
    }
#endif
    opt_section("Reset");
    if (opt_button("Restore all video defaults",
                   "Resets Display, Rendering, Temporal AA, Anisotropic filtering, HDR, and Compatibility settings to "
                   "tested defaults. Display mode changes are staged until Apply is pressed.")) {
        pending_screen = SCREEN_WINDOWED;
        pending_resolution = WINDOW_RES_AUTO;
        display_pending_edits = (pending_screen != g_settings.screen_mode ||
                                 pending_resolution != g_settings.window_resolution);
        g_settings.show_fps = false;
        g_settings.present_fifo = false;
        g_settings.hdr = false;
        g_settings.hdr_peak = 600;
        g_settings.hdr_paper = 200;
        g_settings.mp4_upscale = MP4_TAA_NATIVE;
        g_settings.mp4_fsr_sharpness = 0;
        g_settings.aniso_level = 0;
        g_settings.aniso16 = false;
        g_settings.res_mode = g_default_res_mode;
        g_settings.res_auto = true;
        g_settings.upscaler = g_default_upscaler;
        g_settings.upscaler_auto = true;
        g_settings.antialias = AA_OFF;
        g_settings.sharpen = SHARPEN_AUTO;
        for (int i = 0; i < GPU_COMPAT_N; i++)
            g_settings.gpu_compat[i] = (i == GPU_OVERLAP || i == GPU_RECORDER) ? GPU_OFF : GPU_AUTO;
        changed = true;
        menu_notice(display_pending_edits
                        ? "Video defaults restored (press Apply display changes for window mode)"
                        : "All video settings restored to defaults", 5);
    }
    if (changed) {
        settings_save();
        if (restart_note) menu_notice("Saved — restart MP4ReCOMP to apply", 5);
        else if (live_note) menu_notice("Saved and applied", 3);
    }
    opt_end();
}

extern "C" bool cosmetics_seed_on(void);  // runtime/cosmetics_seed.c

// Cosmetics: tunic / heart colours, live (runtime/nvn/texpatch.c), and recolours by draw (runtime/nvn/recolour*.c);
// a seed made with "Random cosmetics" fills the rows left on Default (shown as "Seed: <colour>")


static void tab_audio(void) {
    bool changed = false;
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%",
                   "Master game volume. 100% is the game's native output level; higher values boost volume. Applies immediately.")) {
        g_settings.volume = pct / 100.0f;
        changed = true;
        menu_notice("Audio volume saved and applied", 3);
    }
    if (opt_toggle("Room reverb", &g_settings.reverb, true,
                   "Enables environmental echo and reverb in caves, corridors, and large rooms. Applies immediately.")) {
        changed = true;
        menu_notice("Room reverb saved and applied", 3);
    }
    if (opt_toggle("Movie audio", &g_settings.movie_audio, true,
                   "Enables audio playback in pre-rendered movies. Applies the next time a movie starts.")) {
        changed = true;
        menu_notice("Movie audio saved (applies on next movie)", 4);
    }
    opt_section("Reset");
    if (opt_button("Restore audio defaults", "Resets Volume to 100%, Room reverb On, and Movie audio On.")) {
        g_settings.volume = 1.0f;
        g_settings.reverb = true;
        g_settings.movie_audio = true;
        changed = true;
        menu_notice("Audio settings restored to defaults", 4);
    }
    if (changed) settings_save();
    opt_end();
}

// Quit: back to the launcher (in game: the game reboots to it) or out to the desktop. Each asks first (progress
// since the last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the launcher)
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: launcher?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? TR("\n\nProgress since your last save is lost.", "\n\nO progresso desde o último save se perde.") : "";
    char d1[300], d2[300];
    snprintf(d1, sizeof d1, "%s%s", TR("Leaves the game and returns to the MP4ReCOMP launcher.",
                                       "Sai do jogo e volta para o launcher do MP4ReCOMP."), lost);
    snprintf(d2, sizeof d2, "%s%s", TR("Closes MP4ReCOMP.", "Fecha o MP4ReCOMP."), lost);
    opt_begin("##quit", scale);
    opt_section(TR("Quit", "Sair"));
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already in launcher)
        if (opt_action(TR("Quit to Launcher", "Sair para o Launcher"), "",
                       in_game ? d1 : TR("You're already in the launcher.", "Você já está no launcher."))) ask = 1;
        if (opt_action(TR("Quit to Desktop", "Sair para a área de trabalho"), "", d2)) ask = 2;
    } else {
        if (opt_action(ask == 1 ? TR("Yes, quit to Launcher", "Sim, sair para o Launcher")
                                : TR("Yes, quit to Desktop", "Sim, sair para a área de trabalho"), "", ask == 1 ? d1 : d2)) {
            settings_save();
            if (ask == 1) {
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
        if (opt_action(TR("Cancel", "Cancelar"), "", TR("Stays where you are.", "Continua onde está."))) ask = 0;
    }
    opt_end();
}

// MP4ReCOMP Game page: text language and menu shortcuts
static void tab_game(void) {
    bool changed = false;
    opt_begin("##game", ImGui::GetFontSize() / 34);
    opt_section("Game");
    {   // System language reported to the game (runtime/settings.c, services/am.c, services/hid_set.c)
        char autol[64];
        snprintf(autol, sizeof autol, "Auto (%s)", settings_language_name());
        const char *names[N_LANGUAGES];
        names[0] = autol;
        for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
        if (opt_choice("Game language", &g_settings.language, names, N_LANGUAGES, LANG_AUTO,
                       "The game's text language, matching the Switch system language setting. "
                       "Applies when the game restarts (Quit > Quit to Launcher, then Play).")) {
            changed = true;
            menu_notice("Game language saved — applies on next launch", 4);
        }
    }
    opt_section("This menu");
    opt_button("Shortcuts",
               "Open / close settings: F1 (keyboard), Guide / Home button, or Back + Start (controller).\n"
               "Change tabs: L / R (Q / E). Back / close menu: B or Esc.\n"
               "KB/M cursor (when enabled): Left-click viewport to capture; Esc or F1 to release.\n"
               "Fullscreen: F11 or Alt+Enter.");
    opt_section("Reset");
    if (opt_button("Restore game defaults", "Resets Game language to Auto.")) {
        g_settings.language = LANG_AUTO;
        changed = true;
        menu_notice("Game settings restored to defaults", 4);
    }
    if (changed) settings_save();
    opt_end();
}

extern "C" bool inventory_overlay_wanted(void);
extern "C" bool tracker_overlay_wanted(void);
extern "C" bool tracker_dungeon_wanted(void);
extern "C" void tracker_dungeon_draw(ImVec2 display, ImFont *font);
extern "C" void tracker_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool chaos_overlay_wanted(void);
extern "C" void chaos_overlay_draw(ImVec2 display, ImFont *font);
extern "C" void inventory_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool race_overlay_wanted(void);
extern "C" void race_overlay_draw(ImVec2 display, ImFont *font, float scale);
extern "C" bool pickup_flyin_wanted(void);  // (silent pickups: pickup_flyin.mm)
extern "C" void pickup_flyin_draw(ImVec2 display, ImFont *font, float scale);
extern "C" bool race_overlay_key(char *out, size_t cap);

// ---- reusing the overlay's last drawing (LARECOMP_OVERLAY_CACHE=0: off, a new ImGui frame every present as before)
// While only the FPS counter and / or the run timer are up (no menu, no input, nothing interactive or animated), the
// overlay draws the same thing frame after frame: ImGui's NewFrame + layout + Render then run for nothing on the
// render thread. Their drawing is described by a key (the text shown, the window size); while it stays the same, the
// last frame's draw data (ImGui keeps it until the next NewFrame) is drawn again. Only after three frames in a row
// built with that key: an auto-sized window (the FPS counter) settles over the frames after its text changes.
// The FPS counter then shows the same average as ImGui's io.Framerate (the last 60 frame times), sampled twice a
// second instead of every frame.
static int g_ov_cache = -1;
static char g_ov_key[96];
static int g_ov_same;  // frames built in a row with g_ov_key
static float g_fps_dt[60];
static int g_fps_n, g_fps_i;
static double g_fps_sum, g_fps_shown, g_fps_at;
static void fps_note(double now, float dt) {
    if (g_fps_n == 60) g_fps_sum -= g_fps_dt[g_fps_i];
    else g_fps_n++;
    g_fps_dt[g_fps_i] = dt;
    g_fps_sum += dt;
    g_fps_i = (g_fps_i + 1) % 60;
    if (now - g_fps_at >= 0.5 || now < g_fps_at) {
        g_fps_at = now;
        g_fps_shown = g_fps_sum > 0 ? g_fps_n / g_fps_sum : 0;
    }
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImVec4(0.733f, 0.486f, 0.98f, 1), "%s", TR("Enter your name", "Digite seu nome"));
    ImGui::PopFont();
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        int units = kbd_cut(g_kbd_text, g_kbd_max);
        ImGui::TextDisabled(TR("Enter  confirm      Esc  cancel      (%d / %d)", "Enter  confirma      Esc  cancela      (%d / %d)"),
                            units, g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    g_kbd.store(1, std::memory_order_release);
    input_reset();
    menu_clear_queued_input();
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (getenv("LARECOMP_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("LARECOMP_KBD_AUTO")); g_kbd = 2; }
    // Re-present only while the game itself doesn't: a game with its own render thread (Pokémon Z-A) keeps presenting
    // (its menu_render draws this dialog), and two threads in the backend at once break it (ImGui, Vulkan)
    extern uint64_t renderer_present_count(void);
    uint64_t seen = renderer_present_count(), quiet_since = SDL_GetTicks();
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        if (renderer_present_count() != seen) {
            seen = renderer_present_count();
            quiet_since = t0;
        } else if (t0 - quiet_since >= 250) {
            backend_represent();
            seen = renderer_present_count();
        }
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    kbd_cut(g_kbd_text, g_kbd_max);  // (whatever entered it: typed, on-screen keys, the test hook)
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    input_reset();
    menu_clear_queued_input();
    g_kbd.store(0, std::memory_order_release);
    return ok;
}

// LARECOMP_MENU_FOCUS_LOG=1 (test; tools/menu_focus_sweep.sh): every Down / Up on a page of option rows is checked a
// few frames later against the rows' order and logged "[menu] focus check ... OK / FAIL": the first Down after a tab
// switch (however it came) or the menu opening, and Down from the tab bar, land on the page's first enabled row; Down
// goes to the next row (the last one stays), Up to the row before, and Up from the top row onto the selected tab.
static void focus_check(bool down, bool up, bool any_down, int focused_tab, int tab, const char *tab_name) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_MENU_FOCUS_LOG") != NULL;
    if (!on) return;
    static int shown = -1000, due_in, want, from, prev_focus = -1;  // (want: a row index, -1: the selected tab)
    static bool first_down_due;
    static const char *what;
    if (tab != shown || g_page_fresh_seen) shown = tab, first_down_due = true, g_page_fresh_seen = false, prev_focus = -1;
    int n = opt_row_count(), first = opt_first_row(), focus = opt_focused_row();
    if (any_down && !down) first_down_due = false;  // (a held Down's repeat: the first Down was checked or skipped)
    if ((down || up) && !due_in && n > 0) {
        from = prev_focus, due_in = 4;
        if (down && (first_down_due || from < 0)) want = first, what = first_down_due ? "first Down" : "Down from the tab bar";
        else if (down) want = from + 1 < n ? from + 1 : from, what = "Down";
        else if (from > 0) want = from - 1, what = "Up";
        else if (from == 0) want = -1, what = "Up from the top row";
        else due_in = 0;  // (Up on the tab bar: not a page move)
        if (down) first_down_due = false;
    } else if (down && n == 0 && first_down_due) {
        first_down_due = false;
        LOG("[menu] focus check: first Down on %s SKIP (no option rows)\n", tab_name);
    }
    prev_focus = focus;
    if (!due_in || --due_in) return;
    bool ok = want >= 0 ? focus == want : focused_tab == tab;
    char got[160];
    if (focus >= 0) snprintf(got, sizeof got, "\"%s\"", opt_row_label(focus));
    else snprintf(got, sizeof got, "tab %d", focused_tab);
    char exp[160];
    if (want >= 0) snprintf(exp, sizeof exp, "\"%s\"", opt_row_label(want));
    else snprintf(exp, sizeof exp, "tab %d", tab);
    LOG("[menu] focus check: %s on %s from %s -> %s (want %s) %s\n", what, tab_name,
        from >= 0 ? opt_row_label(from) : "the tab bar", got, exp, ok ? "OK" : "FAIL");
}

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are greyed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[12];
    int ntabs = 0;
    // MP4-only, generic tabs: Controls, Video, Audio, Game, Quit.
    // Inherited LA pages and ZA online controls have no navigation entry.
    menu_la_tabs = false;  // MP4-00C: no legacy Link's Awakening gameplay tabs
    if (prelaunch) tabs[ntabs++] = {TR("Files", "Arquivos"), -1, true};
    const char *names[] = {TR("Controls", "Controles"), TR("Video", "Vídeo"), TR("Audio", "Áudio"),
                           TR("Game", "Jogo"), TR("Quit", "Sair")};
    static const int ids[] = {8, 0, 1, 10, 9};
    for (int i = 0; i < 5; i++)
        if (ids[i] != 9 || !prelaunch) tabs[ntabs++] = {names[i], ids[i], true};
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    bool switching = false;  // (L / R this frame: the page changes next frame)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor goes onto the new tab (left behind on the tab bar, A on it switched straight back - user
            // 2026-10-11; left in the old page, it stayed on a row that is gone, and Down went on from where that row
            // had been)
            g_focus_tab = tabs[i].id, g_focus_frames = 0;
            switching = true;
        }
    }
    bool down = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    bool up = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp) ||
                                        ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp) || ImGui::IsKeyPressed(ImGuiKey_UpArrow));
    // The first Down on a page just switched to (L / R, a click or A on a tab, the menu opening), or Down with the
    // cursor on the tab bar: the page's first enabled row, top to bottom - never ImGui's pick from wherever its cursor
    // was (a row of the page before, the tab bar's x). Option rows take it (opt_focus_first); a page without them gets
    // its first control (g_page_focus_next).
    if (ImGui::GetIO().MouseClicked[0]) g_page_fresh = false;  // (the mouse went into the page)
    bool down_from_tab = down && !switching &&
                         ((focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible) || g_page_fresh);
    if (down_from_tab) {
        ImGui::NavMoveRequestCancel();  // (ImGui's own move this frame)
        g_page_fresh = false;
        g_focus_tab = -99, g_focus_frames = 0;  // (the cursor stops going back to the tab)
    }
    opt_focus_first(down_from_tab);
    // Up / Down on a page of option rows: the next / previous row in order (opt_nav_step), not ImGui's spatial pick
    if ((down || up) && !down_from_tab && !switching && opt_nav_step(down ? 1 : -1)) ImGui::NavMoveRequestCancel();
    opt_frame_reset();
    // The cursor moved out of the page (ImGui's pick, applied this frame for last frame's press - Up from the page's
    // top control): onto the selected tab. ImGui's pick was the tab nearest the control's x (Controls, from most
    // rows), or the close button
    ImGuiContext &g = *ImGui::GetCurrentContext();
    ImGuiWindow *root = ImGui::GetCurrentWindow()->RootWindow;
    static bool nav_in_page;  // (the frame before: the cursor on a control of the page - its child windows)
    if (nav_in_page && g.NavJustMovedToId && g.NavWindow == root && !any_popup) g_focus_tab = -100, g_focus_frames = 0;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[80];
            // (the tab's id after ###: its label changes with the language, its selection mustn't)
            snprintf(lbl, sizeof lbl, menu_la_tabs ? (prelaunch ? " %s ###t%d" : "  %s  ###t%d") : "   %s   ###t%d", t.name, t.id);
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a gold bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colours go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {
                ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(1, 1, 1, 0.14f));
                ImGui::PushStyleColor(ImGuiCol_TabHovered, ImVec4(1, 1, 1, 0.14f));
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = 8;  // (no Prelaunch in game: Controls, the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            if (in_game && g_menu_font_nav) ImGui::PushFont(g_menu_font_nav);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            if (in_game && g_menu_font_nav) ImGui::PopFont();
            ImGui::PopStyleColor(lit ? 3 : 1);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            if (lit) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 4 * scale > 2 ? 4 * scale : 2;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 2, b.y - h), ImVec2(b.x - 2, b.y),
                                                          (in_game ? IM_COL32(187, 124, 250, 255) : IM_COL32(194, 59, 88, 255)));  // focused tab
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                if (t.id != g_shown_tab) g_shown_tab = t.id, g_page_fresh = true, g_page_focus_next = false;
                g_tab = t.id;
                ImGui::Spacing();
                ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None,  // (the rest of the window: no hint line)
                                  ImGuiWindowFlags_NavFlattened);
                if (g_page_focus_next) {  // (a page without option rows: its first control)
                    g_page_focus_next = false;
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_display(); break;
                case 1: tab_audio(); break;
                case 8: controls_tab_draw(scale); break;
                case 9: tab_quit(scale, in_game); break;
                case 10: tab_game(); break;
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                // no enabled option row took the cursor: the page's first control, next frame (SetKeyboardFocusHere:
                // the first item that takes the cursor, in order)
                if (opt_focus_first_left() && down_from_tab) g_page_focus_next = true;
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first_left();  // (no page drawn: nothing took it)
        ImGui::EndTabBar();
    }
    nav_in_page = g.NavWindow && g.NavWindow != g.NavWindow->RootWindow && g.NavWindow->RootWindow == root;
    // (checks: fresh presses only - a held key's repeats come faster than a check's few frames)
    bool down1 = down && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) ||
                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, false) || ImGui::IsKeyPressed(ImGuiKey_DownArrow, false));
    bool up1 = up && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp, false) || ImGui::IsKeyPressed(ImGuiKey_UpArrow, false));
    for (int k = 0; k < ntabs; k++)
        if (tabs[k].id == g_tab) focus_check(down1, up1, down, focused_tab, g_tab, tabs[k].name);
}

extern void opt_metro_launcher_theme(bool enabled);

static void metro_menu_colors(bool in_game, bool has_prelaunch) {
    // UIX 2.0 palette overrides for launcher Settings AND in-game F1 (Design Kit v2.0 tokens).
    // Scoped style is restored immediately after drawing.
    if (in_game || has_prelaunch) {
        ImVec4 *c = ImGui::GetStyle().Colors;
        c[ImGuiCol_WindowBg] = ImVec4(10.f/255.f, 8.f/255.f, 18.f/255.f, .95f);
        c[ImGuiCol_ChildBg] = in_game
            ? ImVec4(19.f/255.f, 14.f/255.f, 28.f/255.f, .88f)
            : ImVec4(19.f/255.f, 14.f/255.f, 28.f/255.f, .0f);
        c[ImGuiCol_PopupBg] = ImVec4(20.f/255.f, 14.f/255.f, 30.f/255.f, .98f);
        c[ImGuiCol_Border] = ImVec4(101.f/255.f, 65.f/255.f, 121.f/255.f, .55f);
        c[ImGuiCol_Text] = ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f);
        c[ImGuiCol_TextDisabled] = ImVec4(168.f/255.f, 156.f/255.f, 183.f/255.f, 1.f);
        c[ImGuiCol_TabSelected] = ImVec4(113.f/255.f, 54.f/255.f, 165.f/255.f, .55f);
        c[ImGuiCol_TabSelectedOverline] = ImVec4(187.f/255.f, 100.f/255.f, 255.f/255.f, 1.f);
        c[ImGuiCol_TabHovered] = ImVec4(169.f/255.f, 31.f/255.f, 59.f/255.f, .55f);
        c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
        c[ImGuiCol_CheckMark] = ImVec4(187.f/255.f, 100.f/255.f, 255.f/255.f, 1.f);
        c[ImGuiCol_SliderGrab] = ImVec4(194.f/255.f, 107.f/255.f, 255.f/255.f, 1.f);
        c[ImGuiCol_SliderGrabActive] = ImVec4(212.f/255.f, 147.f/255.f, 255.f/255.f, 1.f);
        c[ImGuiCol_FrameBg] = ImVec4(23.f/255.f, 16.f/255.f, 31.f/255.f, 1.f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(56.f/255.f, 32.f/255.f, 72.f/255.f, 1.f);
        c[ImGuiCol_FrameBgActive] = ImVec4(113.f/255.f, 54.f/255.f, 165.f/255.f, .65f);
        c[ImGuiCol_HeaderHovered] = ImVec4(113.f/255.f, 54.f/255.f, 165.f/255.f, .45f);
        c[ImGuiCol_HeaderActive] = ImVec4(169.f/255.f, 31.f/255.f, 59.f/255.f, .65f);
        c[ImGuiCol_Button] = ImVec4(32.f/255.f, 23.f/255.f, 41.f/255.f, 1.f);
        c[ImGuiCol_ButtonHovered] = ImVec4(56.f/255.f, 32.f/255.f, 72.f/255.f, 1.f);
        c[ImGuiCol_ButtonActive] = ImVec4(169.f/255.f, 31.f/255.f, 59.f/255.f, .85f);
        c[ImGuiCol_NavCursor] = ImVec4(212.f/255.f, 147.f/255.f, 255.f/255.f, 1.f);
        c[ImGuiCol_TextSelectedBg] = ImVec4(187.f/255.f, 100.f/255.f, 255.f/255.f, .32f);
    }
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    metro_menu_colors(in_game, prelaunch != NULL);
    ImGui::GetStyle().ScaleAllSizes(scale);
    // Existing option-row styling now applies to the F1 menu as well.
    extern void opt_metro_launcher_theme(bool enabled);
    opt_metro_launcher_theme(in_game || prelaunch != NULL);
    tabs_body(scale, in_game, prelaunch);
    opt_metro_launcher_theme(false);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// UIX 2.0: render one settings section directly inside the launcher's 5-group sidebar Settings body
// (section: 0 = Video, 1 = Audio, 2 = Controls, 3 = Game)
void menu_draw_single_section(int section, float scale, ImFont *font, ImFont *font_big, bool focus_first) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    menu_la_tabs = false;
    ImGuiStyle saved = ImGui::GetStyle();
    style_init();
    metro_menu_colors(false, true);
    ImGui::GetStyle().ScaleAllSizes(scale);
    extern void opt_metro_launcher_theme(bool enabled);
    opt_metro_launcher_theme(true);
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    bool down = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    bool up = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp) ||
                                        ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp) ||
                                        ImGui::IsKeyPressed(ImGuiKey_UpArrow));
    opt_focus_first(focus_first);
    if ((down || up) && !focus_first && opt_nav_step(down ? 1 : -1)) ImGui::NavMoveRequestCancel();
    opt_frame_reset();
    switch (section) {
    case 0: tab_display(); break;
    case 1: tab_audio(); break;
    case 2: controls_tab_draw(scale); break;
    case 3: tab_game(); break;
    }
    opt_focus_first_left();
    opt_metro_launcher_theme(false);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// Whether menu_render draws anything: the menu, the keyboard, an overlay (FPS, inventory, tracker, chaos, race, a
// pickup card).
static bool render_needed(bool open, bool kbd, bool inv, bool trk, bool trkd, bool chaos, bool race, bool flyin) {
    return open || kbd || g_settings.show_fps || inv || trk || trkd || chaos || race || flyin;
}

#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load();
    bool inv = !open && inventory_overlay_wanted();
    bool trk = !open && tracker_overlay_wanted();
    bool trkd = !open && tracker_dungeon_wanted();
    bool chaos = !open && chaos_overlay_wanted();
    bool kbd = g_kbd.load() == 1;
    bool notice = SDL_GetTicks() < g_notice_until.load();  // (menu_notice: a line at the bottom for a few seconds)
    bool race = race_overlay_wanted();  // (run timer, race seed hash: race_overlay.mm)
    bool flyin = pickup_flyin_wanted() && !open;  // (a silent pickup's card)
    if (!render_needed(open, kbd, inv, trk, trkd, chaos, race, flyin) && !notice) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        g_ov_same = 0;  // (shown again: built afresh first)
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    if (g_ov_cache < 0) g_ov_cache = !getenv("LARECOMP_OVERLAY_CACHE") || atoi(getenv("LARECOMP_OVERLAY_CACHE")) != 0;
    char key[sizeof g_ov_key];
    key[0] = 0;
    if (g_ov_cache) {
        fps_note(now, io.DeltaTime);
        char rk[64];
        // (only the FPS counter and the run timer; input only reaches ImGui while the menu or the name entry is up)
        if (!open && !kbd && !inv && !trk && !trkd && !chaos && !flyin && race_overlay_key(rk, sizeof rk)) {
            pthread_mutex_lock(&q_lock);
            bool events = !q_events.empty();
            pthread_mutex_unlock(&q_lock);
            if (!events) snprintf(key, sizeof key, "%.0fx%.0f fps %d %.0f | %s", tw, th, (int)g_settings.show_fps,
                                  g_settings.show_fps ? g_fps_shown : 0.0, rk);
        }
        ImDrawData *dd = ImGui::GetDrawData();
        if (key[0] && g_ov_same >= 3 && !strcmp(key, g_ov_key) && dd && dd->Valid) {
            g_text_busy = false;  // (the menu is closed)
#ifdef __APPLE__
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            ImGui_ImplMetal_NewFrame(rp);  // (the backend's target description only)
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_RenderDrawData(dd, cb, enc);
            [enc endEncoding];
#else
            void *oc = vk_overlay_begin(cmd);  // (as below)
            ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)oc);
            vk_overlay_end(cmd, oc);
#endif
            return;
        }
        if (key[0] && !strcmp(key, g_ov_key)) g_ov_same++;
        else { memcpy(g_ov_key, key, sizeof key); g_ov_same = key[0] ? 1 : 0; }
    }
    if (g_clear_imgui_input.exchange(false, std::memory_order_acquire)) io.ClearInputKeys();
    drain_events(io);
    // UIX 2.0 fonts are baked at 30/48 px (~2x 720p, matching launcher.mm): scale * 0.75 renders at
    // 15/24 px at 720p and 22.5/36 px at 1080p — exact 1:1 parity with Launcher Settings.
    float scale = (float)(th / 1080.0);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale * 0.75f;

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

    if (g_settings.show_fps) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(0.5f);
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::Text("%.0f fps", g_ov_cache ? g_fps_shown : io.Framerate);
        ImGui::End();
    }

    if (notice) {  // menu_notice: a line at the bottom for a few seconds
        char text[sizeof g_notice_text];
        pthread_mutex_lock(&q_lock);
        memcpy(text, g_notice_text, sizeof text);
        pthread_mutex_unlock(&q_lock);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 40 * scale), 0, ImVec2(0.5f, 1));
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(io.DisplaySize.x * 0.8f, FLT_MAX));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(22.f/255.f, 15.f/255.f, 32.f/255.f, 0.94f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(187.f/255.f, 100.f/255.f, 255.f/255.f, 0.78f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * scale);
        ImGui::Begin("##notice", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PushTextWrapPos(io.DisplaySize.x * 0.75f);
        ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.0f), "%s", text);
        ImGui::PopTextWrapPos();
        ImGui::End();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
    }

    if (race) race_overlay_draw(io.DisplaySize, g_menu_font_big, scale);
    if (flyin) pickup_flyin_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont(), scale);
    if (trk) tracker_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (chaos) chaos_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (trkd) tracker_dungeon_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (inv) {
        inventory_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    }

    if (open) {
        // F1 uses the native menu path: keep the theme local to the open settings menu.
        ImGuiStyle saved_f1_style = ImGui::GetStyle();
        metro_menu_colors(true, false);
        opt_metro_launcher_theme(true);
        // dim the game behind the menu (towards the start screen's night blue)
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(11, 11, 17, 150));
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;  // (all the height: a slim margin)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // header as on the start screen's Settings: the title, and a close X in the corner (B / Esc too). ("Title
        // screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home; user 2026-10-11.)
        {   // UIX 2.0 Helmet icon (fallback to geometric visor crest), then Science Gothic title
            float icon_sz = g_font_big ? (g_font_big->FontSize * io.FontGlobalScale * 0.92f) : (ImGui::GetFontSize() * 1.45f);
            ImVec2 o = ImGui::GetCursorScreenPos();
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (g_menu_helmet_tex) {
                float y_off = 2.0f * scale;
                dl->AddImage((ImTextureID)(uintptr_t)g_menu_helmet_tex,
                             ImVec2(o.x, o.y + y_off), ImVec2(o.x + icon_sz, o.y + y_off + icon_sz));
                ImGui::Dummy(ImVec2(icon_sz + 4.0f * scale, 1));
            } else {
                float u = icon_sz / 30.0f;
                o.y += 2.0f * scale;
                auto Q = [&](float x, float y) { return ImVec2(o.x + x * u, o.y + y * u); };
                ImVec2 outer[] = {Q(15, 2), Q(28, 15), Q(15, 28), Q(2, 15)};
                dl->AddConvexPolyFilled(outer, 4, IM_COL32(70, 19, 38, 255));
                dl->AddPolyline(outer, 4, IM_COL32(225, 69, 101, 255), ImDrawFlags_Closed, 2.0f * u);
                ImVec2 inner[] = {Q(15, 8), Q(22, 15), Q(15, 22), Q(8, 15)};
                dl->AddPolyline(inner, 4, IM_COL32(187, 100, 255, 230), ImDrawFlags_Closed, 1.5f * u);
                dl->AddCircleFilled(Q(15, 15), 3.0f * u, IM_COL32(246, 243, 251, 255), 16);
                ImGui::Dummy(ImVec2(icon_sz + 4.0f * scale, 1));
            }
            ImGui::SameLine();
        }
        ImGui::PushFont(g_font_big);
        ImGui::TextColored(ImVec4(246.f/255.f, 243.f/255.f, 251.f/255.f, 1.f), "MP4");
        ImGui::SameLine(0, 0);
        ImGui::TextColored(ImVec4(225.f/255.f, 69.f/255.f, 101.f/255.f, 1.f), "ReCOMP");
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(187.f/255.f, 100.f/255.f, 255.f/255.f, 1.f), "  %s", TR("Settings", "Configurações"));
        ImGui::PopFont();
        {
            float bx = 44 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ui_invisible_button("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = hot ? IM_COL32(194, 59, 88, 255) : IM_COL32(182, 173, 185, 255);
            float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * scale);
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && !controls_ui_took_back() &&
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
        opt_metro_launcher_theme(false);
        ImGui::GetStyle() = saved_f1_style;
    }

    if (kbd) keyboard_draw(io, scale);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    // ImGui records its commands itself. Not into cmd, the window image's command buffer, while the recorder thread
    // (record.c) may still be recording it (one thread at a time on a command buffer and its pool: f054d8b, the device
    // loss entering Mabe Village), and without waiting for the recorder to catch up every frame either (a full drain:
    // 20-30 ms a frame on the Steam Deck): into a secondary command buffer of device.c's, which the recorder executes
    // in cmd in order - after the uploads queued above (overlay icons). Decided right here, where the draw data is
    // final, so an overlay turning on during this function can't miss it. (Recorder off: into cmd directly.)
    void *oc = vk_overlay_begin(cmd);
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)oc);  // inside the window image's rendering
    vk_overlay_end(cmd, oc);
#endif
}

#ifndef __APPLE__
#include "shader_prep.h"

// PERF2-03 + UIX 2.0: Startup shader-preparation progress screen rendered on the main thread (ui_run) while
// shader_prep_boot() runs before the game presents its first frame. Mirrors the UIX 2.0 Morph Ball experience
// over space.jpg with Science Gothic + Exo 2 typography and truthful progress.
static void sp_draw_tracked(ImDrawList *dl, ImFont *f, float px_size, float x, float y, ImU32 col, const char *t, float track) {
    float cx = x;
    for (const char *p = t; *p;) {
        unsigned c;
        int n = ImTextCharFromUtf8(&c, p, NULL);
        if (n <= 0) break;
        char one[8] = {0};
        memcpy(one, p, (size_t)n < sizeof one ? (size_t)n : sizeof one - 1);
        dl->AddText(f, px_size, ImVec2(cx, y), col, one);
        cx += f->CalcTextSizeA(px_size, FLT_MAX, 0.0f, one).x + track;
        p += n;
    }
}
static float sp_tracked_width(ImFont *f, float px_size, const char *t, float track) {
    float w = 0.0f;
    for (const char *p = t; *p;) {
        unsigned c;
        int n = ImTextCharFromUtf8(&c, p, NULL);
        if (n <= 0) break;
        char one[8] = {0};
        memcpy(one, p, (size_t)n < sizeof one ? (size_t)n : sizeof one - 1);
        w += f->CalcTextSizeA(px_size, FLT_MAX, 0.0f, one).x + (p[n] ? track : 0.0f);
        p += n;
    }
    return w;
}

extern "C" void menu_render_shader_prep_ex(void *cmd, int tw, int th, const ShaderPrepStatus *override_st) {
    if (!cmd || tw <= 0 || th <= 0) return;
    if (!g_ctx) init();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    io.DeltaTime = 1.0f / 60.0f;
    io.FontGlobalScale = 1.0f;

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();

    ShaderPrepStatus st = {};
    if (override_st) st = *override_st;
    else shader_prep_status(&st);

    const float s = (float)th / 720.0f;
    const float W = (float)tw, H = (float)th;
    const float cx = W * 0.5f;
    const bool reduced = launcher_reduced_motion();
    const double t_sec = override_st ? 0.825 : ((double)SDL_GetTicks() / 1000.0);

    ImFont *f_disp = g_menu_font_big ? g_menu_font_big : (g_font_big ? g_font_big : ImGui::GetFont());
    ImFont *f_body = g_menu_font ? g_menu_font : (g_font ? g_font : ImGui::GetFont());

    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    // 1. Full-bleed violet space backdrop matching launcher secondary/preparation views
    mp4_uix::draw_space_cover(dl, g_menu_space_tex, g_menu_space_w, g_menu_space_h, ImVec2(0, 0), ImVec2(W, H));

    // Vertical layout anchor (centered cleanly at any aspect/resolution)
    float base_y = fmaxf(38.0f * s, (H - 520.0f * s) * 0.44f);

    // 2. Centered kicker
    const char *kicker = st.cancelled ? "MP4RECOMP  \xe2\x80\xa2  SKIPPING" : "MP4RECOMP  \xe2\x80\xa2  SHADER PREPARATION";
    float k_px = 11.5f * s, k_tr = 2.6f * s;
    float kw = sp_tracked_width(f_disp, k_px, kicker, k_tr);
    sp_draw_tracked(dl, f_disp, k_px, cx - kw * 0.5f, base_y, IM_COL32(212, 155, 248, 255), kicker, k_tr);

    // 3. Morph Ball orb scene with progress-responsive pulsing emissive seam, stretched lighting & orbit rings
    bool has_total = st.total > 0;
    float frac = has_total ? fminf(1.0f, fmaxf(0.0f, (float)st.done / (float)st.total)) : 0.0f;
    mp4_uix::MorphBallParams mb = {};
    mb.center = ImVec2(cx, base_y + 150.0f * s);
    mb.scale = s;
    mb.orb_tex = g_menu_orb_tex;
    mb.orb_emi_tex = g_menu_orb_emi_tex;
    mb.orb_bloom_tex = g_menu_orb_bloom_tex;
    mb.t_sec = t_sec;
    mb.progress = has_total ? frac : -1.0f;
    mb.active = !st.cancelled;
    mb.complete = false;
    mb.blocked = false;
    mb.reduced_motion = reduced;
    mb.complete_t = 0.0f;
    mp4_uix::draw_morphball_orb(dl, mb);

    // 4. Science Gothic Bold heading
    float ty = base_y + 290.0f * s;
    const char *heading = st.cancelled ? "SKIPPING SHADER PREPARATION" : "PREPARING SHADERS";
    float h_px = 25.0f * s, h_tr = 3.0f * s;
    float hw = sp_tracked_width(f_disp, h_px, heading, h_tr);
    sp_draw_tracked(dl, f_disp, h_px, cx - hw * 0.5f, ty, IM_COL32(246, 243, 251, 255), heading, h_tr);
    ty += f_disp->CalcTextSizeA(h_px, FLT_MAX, 0.0f, "A").y + 8.0f * s;

    // 5. Honest stage description (Exo 2)
    const char *stage_desc = st.cancelled ? "Booting immediately \xe2\x80\x94 unseen shaders will compile during play."
                           : st.active == 1 ? "Indexing known shader variants from previous sessions..."
                           : st.active == 3 ? "Finishing graphics pipeline cache..."
                           : "Translating and building known shader variants...";
    float d_px = 14.5f * s;
    ImVec2 ds2 = f_body->CalcTextSizeA(d_px, FLT_MAX, 0.0f, stage_desc);
    dl->AddText(f_body, d_px, ImVec2(cx - ds2.x * 0.5f, ty), IM_COL32(198, 180, 220, 255), stage_desc);
    ty += ds2.y + 18.0f * s;

    // 6. UIX 2.0 glowing violet progress bar (560x16 reference geometry)
    float bw = fminf(560.0f * s, W - 120.0f * s), bh = 16.0f * s, bx = cx - bw * 0.5f;
    mp4_uix::draw_uix_progress_bar(dl, ImVec2(bx, ty), ImVec2(bx + bw, ty + bh), s, frac, !has_total, false, t_sec, reduced);
    ty += bh + 10.0f * s;

    // 7. Real progress counts left (Exo 2) + Science Gothic Bold percentage right
    double secs = (double)st.elapsed_ms / 1000.0;
    char left_buf[160], right_buf[32];
    if (has_total) {
        snprintf(left_buf, sizeof left_buf, "%d / %d shaders  \xc2\xb7  %d building  \xc2\xb7  cache %llu hits / %llu misses  \xc2\xb7  %.1fs",
                 st.done, st.total, st.pending, (unsigned long long)st.cache_hits, (unsigned long long)st.cache_misses, secs);
        snprintf(right_buf, sizeof right_buf, "%d%%", (int)(frac * 100.0f + 0.5f));
    } else {
        snprintf(left_buf, sizeof left_buf, "Scanning shader cache  \xc2\xb7  %.1fs", secs);
        snprintf(right_buf, sizeof right_buf, "...");
    }
    float l_px = 12.5f * s, p_px = 15.5f * s;
    dl->AddText(f_body, l_px, ImVec2(bx, ty), IM_COL32(199, 172, 217, 255), left_buf);
    ImVec2 ps = f_disp->CalcTextSizeA(p_px, FLT_MAX, 0.0f, right_buf);
    dl->AddText(f_disp, p_px, ImVec2(bx + bw - ps.x, ty - 2.0f * s), IM_COL32(246, 243, 251, 255), right_buf);
    ty += 30.0f * s;

    // 8. 4-stage shader indicator row (SCAN · TRANSLATE · CACHE · READY)
    static const char *const sh_stages[4] = {"SCAN", "TRANSLATE", "CACHE", "READY"};
    int cur_idx = st.active == 1 ? 0 : st.active == 3 ? 2 : 1;
    float st_px = 10.5f * s, st_tr = 1.4f * s, st_gap = 22.0f * s;
    float sws[4], total_sw = 0.0f;
    for (int i = 0; i < 4; ++i) {
        sws[i] = sp_tracked_width(f_disp, st_px, sh_stages[i], st_tr);
        total_sw += sws[i] + (i < 3 ? st_gap : 0.0f);
    }
    float sx = cx - total_sw * 0.5f;
    for (int i = 0; i < 4; ++i) {
        bool is_done = i < cur_idx;
        bool is_cur = i == cur_idx;
        ImU32 sc = is_cur ? IM_COL32(255, 255, 255, 255)
                 : is_done ? IM_COL32(200, 145, 255, 255)
                           : IM_COL32(131, 115, 143, 255);
        if (is_cur)
            dl->AddRectFilled(ImVec2(sx - 6.0f * s, ty - 3.0f * s), ImVec2(sx + sws[i] + 6.0f * s, ty + 16.0f * s),
                              IM_COL32(194, 107, 255, 40), 4.0f * s);
        sp_draw_tracked(dl, f_disp, st_px, sx, ty, sc, sh_stages[i], st_tr);
        sx += sws[i] + st_gap;
    }
    ty += 30.0f * s;

    // Optional failure warning
    if (st.failed > 0) {
        char fbuf[128];
        snprintf(fbuf, sizeof fbuf, "%d variants failed preparation (will retry or skip safely)", st.failed);
        float f_px = 12.5f * s;
        ImVec2 fs = f_body->CalcTextSizeA(f_px, FLT_MAX, 0.0f, fbuf);
        dl->AddText(f_body, f_px, ImVec2(cx - fs.x * 0.5f, ty), IM_COL32(245, 178, 72, 255), fbuf);
        ty += fs.y + 8.0f * s;
    }

    // 9. Honest footer note + Esc skip hint
    const char *hint = "New areas and unseen variants may still compile during play  \xc2\xb7  Press Esc to skip and boot immediately.";
    float n_px = 12.0f * s;
    ImVec2 ns = f_body->CalcTextSizeA(n_px, FLT_MAX, 0.0f, hint);
    dl->AddText(f_body, n_px, ImVec2(cx - ns.x * 0.5f, ty + 4.0f * s), IM_COL32(168, 156, 183, 255), hint);

    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);
}

extern "C" void menu_render_shader_prep(void *cmd, int tw, int th) {
    menu_render_shader_prep_ex(cmd, tw, th, NULL);
}

extern "C" void menu_render_shader_prep_preview(void *cmd, int tw, int th) {
    ShaderPrepStatus st = {};
    st.active = 2;
    st.done = 142;
    st.total = 210;
    st.pending = 28;
    st.cache_hits = 114;
    st.cache_misses = 28;
    st.elapsed_ms = 2300;
    menu_render_shader_prep_ex(cmd, tw, th, &st);
}
#endif
