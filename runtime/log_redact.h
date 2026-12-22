// CODE-AUDIT-01E (AUD01-020): shareable logs name no Windows user. The user's profile folder (USERPROFILE on Windows,
// HOME elsewhere) is written as <USER> wherever it appears in a log line: C:\Users\<name>\Games\... ->
// <USER>\Games\.... Header-only and static (the program file exports nothing new). Matching ignores case and treats
// / and \ alike; a profile folder shorter than 4 characters (a root) is left alone.
#pragma once
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static inline int rt_redact_eq(char a, char b) {
    if (a == '/') a = '\\';
    if (b == '/') b = '\\';
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    return a == b;
}
// s with the profile folder replaced, in out (n bytes); s itself when there is nothing to replace or no room
static inline const char *rt_redact_user(const char *s, char *out, size_t n) {
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
#else
    const char *home = getenv("HOME");
#endif
    if (!s || !home || !out || n < 8) return s;
    size_t hl = strlen(home);
    while (hl > 1 && (home[hl - 1] == '\\' || home[hl - 1] == '/')) hl--;  // (a trailing separator)
    if (hl < 4) return s;
    size_t o = 0;
    bool any = false;
    for (const char *p = s; *p;) {
        size_t k = 0;
        while (k < hl && p[k] && rt_redact_eq(p[k], home[k])) k++;
        if (k == hl && (p[k] == 0 || p[k] == '\\' || p[k] == '/' || p[k] == '"' || p[k] == ' ' || p[k] == '\n' ||
                        p[k] == ',' || p[k] == ')' || p[k] == ':' || p[k] == '\'')) {
            if (o + 6 >= n) return s;
            memcpy(out + o, "<USER>", 6), o += 6, p += hl, any = true;
            continue;
        }
        if (o + 1 >= n) return s;
        out[o++] = *p++;
    }
    out[o] = 0;
    return any ? out : s;
}
// The same for a log argument: s redacted in one of four per-thread buffers (up to four in one log line)
static inline const char *rt_redact(const char *s) {
    static __thread char bufs[4][1200];
    static __thread int at;
    at = (at + 1) & 3;
    return rt_redact_user(s, bufs[at], sizeof bufs[at]);
}
