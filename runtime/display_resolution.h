// PKZA Custom: Display > Resolution preset policy (window CLIENT size, not game render scale).
// No SDL dependency: Windows/Linux builds can share this, and the mapping can be unit tested.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum { WINDOW_RES_AUTO = 0, WINDOW_RES_720, WINDOW_RES_900, WINDOW_RES_1080,
       WINDOW_RES_1200, WINDOW_RES_1440, WINDOW_RES_COUNT };

static inline const char *window_resolution_ini_name(int preset) {
    switch (preset) {
    case WINDOW_RES_720: return "720p";
    case WINDOW_RES_900: return "900p";
    case WINDOW_RES_1080: return "1080p";
    case WINDOW_RES_1200: return "1200p";
    case WINDOW_RES_1440: return "1440p";
    default: return "auto";
    }
}

static inline int window_resolution_parse(const char *name) {
    // Valid and intentionally finite; a typo in the INI safely becomes Auto.
    if (!name) return WINDOW_RES_AUTO;
    for (int i = WINDOW_RES_720; i < WINDOW_RES_COUNT; i++) {
        const char *a = window_resolution_ini_name(i), *b = name;
        while (*a && *b && *a == *b) a++, b++;
        if (!*a && !*b) return i;
    }
    return WINDOW_RES_AUTO;
}

// Return the effective preset; manual modes bigger than the current display fall back to Auto.
// A screen smaller than 720p receives a safe 16:9 window (not an unlisted user preset).
// AUTO intentionally caps at 2560x1440 even on a 4K+ screen; 1920x1200 is preferred
// to 1920x1080 when the desktop is exactly or at least 1920x1200.
static inline int window_resolution_resolve(int requested, int screen_w, int screen_h, int *out_w, int *out_h) {
    static const int widths[WINDOW_RES_COUNT] = {0, 1280, 1600, 1920, 1920, 2560};
    static const int heights[WINDOW_RES_COUNT] = {0, 720, 900, 1080, 1200, 1440};
    if (screen_w < 1) screen_w = 1280;
    if (screen_h < 1) screen_h = 720;
    int best = WINDOW_RES_AUTO;
    // Preferred choices, descending resolution. The 16:10 preset is not skipped.
    const int rank[] = {WINDOW_RES_1440, WINDOW_RES_1200, WINDOW_RES_1080, WINDOW_RES_900, WINDOW_RES_720};
    for (unsigned i = 0; i < sizeof rank / sizeof rank[0]; ++i) {
        int k = rank[i];
        if (widths[k] <= screen_w && heights[k] <= screen_h) { best = k; break; }
    }
    int chosen = requested > WINDOW_RES_AUTO && requested < WINDOW_RES_COUNT &&
                 widths[requested] <= screen_w && heights[requested] <= screen_h ? requested : best;
    if (chosen != WINDOW_RES_AUTO) {
        *out_w = widths[chosen]; *out_h = heights[chosen];
    } else {
        // Rare smaller-than-720p screen: preserve 16:9 and stay within its desktop.
        int w = screen_w < 1280 ? screen_w : 1280;
        int h = (w * 9) / 16;
        if (h > screen_h) { h = screen_h; w = (h * 16) / 9; }
        *out_w = w > 0 ? w : 1;
        *out_h = h > 0 ? h : 1;
    }
    return chosen;
}


// Windowed mode is deliberately *not* sized edge-to-edge on desktop. A 1440p
// monitor has less usable vertical room after the taskbar and titlebar.
// Auto windowed starts as a normal 720p window; fullscreen Auto still selects
// the largest matching resolution up to 1440p using window_resolution_resolve.
static inline int window_resolution_windowed(int requested, int screen_w, int screen_h,
                                             int usable_w, int usable_h, int *out_w, int *out_h) {
    if (usable_w < 1 || usable_w > screen_w) usable_w = screen_w;
    if (usable_h < 1 || usable_h > screen_h) usable_h = screen_h;
    // Allow space for the window frame and edges, even with a hidden taskbar.
    int limit_w = usable_w > 128 ? usable_w - 96 : usable_w;
    int limit_h = usable_h > 128 ? usable_h - 96 : usable_h;
    int window_preset = requested == WINDOW_RES_AUTO ? WINDOW_RES_720 : requested;
    return window_resolution_resolve(window_preset, limit_w, limit_h, out_w, out_h);
}

#ifdef __cplusplus
}
#endif
