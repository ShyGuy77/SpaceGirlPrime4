// Tests observer installation and transparent Cpu forwarding with fake guest reads.
// Never maps guest memory, loads a game DLL, or invokes any guest/game function.
#include <assert.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "rt.h"
#include "mp4_timing_probe.h"

int g_game_is_la;
__thread uint64_t g_blocked_ns;
static uint64_t now = 1000000000ull;
static unsigned count, original_calls;
static HostFn observers[64];
static uint64_t observed_addresses[64];
static const uint64_t ctx = 0x7240100000ull, manager = 0x7241000000ull;
static float guest_clock = 123;

uint64_t plat_now_ns(void) { return now; }
void plat_sleep_until_ns(uint64_t target) { now = target; }
static void original(Cpu *c) { (void)c; original_calls++; }
GuestFn dispatch_lookup(uint64_t address) { assert(address >= MAIN_BASE); return original; }
void hle_override(uint64_t address, HostFn fn, const char *name) {
    assert(name && count < 64); observed_addresses[count] = address; observers[count++] = fn;
}

typedef struct { uint64_t offset; uint32_t word; } Word;
static const Word words[] = {
    {0x3d87c8,0x52804d08},{0x3d87cc,0x72a00de8},{0x3d87d0,0xf8686808},
    {0x5c3640,0x6dbe23e9},{0x5c3650,0x72a00de8},{0x5c3658,0xf8686808},
    {0x5d04c8,0x52804d08},{0x5d04cc,0x72a00de8},{0x5d04d4,0xf8686808},
    {0x236544,0xbd403260},{0x2a2524,0x52804d08},{0x2a2528,0x72a00de8},
    {0x2a2530,0xf8686ac8},{0x2a253c,0xbd40a500},
#define MP4_TIME_SITE(N,A,W,C,CW) {A,W},{C,CW},
#include "mp4_timing_probe_sites.inc"
#undef MP4_TIME_SITE
};

bool mp4_timing_test_read(uint64_t address, void *out, size_t size) {
    if (size == 4 && address >= MAIN_BASE) {
        for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++)
            if (address - MAIN_BASE == words[i].offset) { memcpy(out, &words[i].word, 4); return true; }
    }
    if (address == ctx + 0x6f0268 && size == 8) { memcpy(out, &manager, 8); return true; }
    if (address == manager + 0xa4 && size == 4) { memcpy(out, &guest_clock, 4); return true; }
    return false;
}

int main(void) {
    unsetenv("MP4_TIMING_PROBE");
    mp4_timing_probe_install();
    assert(count == 0 && !mp4_timing_probe_frame(1)); // off means no overrides
    setenv("MP4_TIMING_PROBE", "1", 1);
    unsetenv("LARECOMP_FNPROF");
    mp4_timing_probe_install();
    assert(count == 45);
    Cpu c;
    memset(&c, 0xa5, sizeof c);
    c.x[1] = 0; // unreadable context must still forward the original unchanged
    Cpu before = c;
    observers[0](&c);
    assert(original_calls == 1 && !memcmp(&before, &c, sizeof c));
    c.x[1] = ctx;
    before = c;
    for (unsigned i = 0; i < count; i++) {
        c.pc = observed_addresses[i]; before = c;
        observers[i](&c);
        assert(!memcmp(&before, &c, sizeof c));
    }
    assert(original_calls == count + 1);
    assert(mp4_timing_probe_frame(5835)); // captured root; no FN_ENTER activation
    assert(SDL_Init(SDL_INIT_EVENTS)); // event queue only; no game or window
    bool closed = false;
    for (unsigned i = 0; i < 4000 && !closed; i++) {
        now += 5000000; // synthetic 5ms host work; probe supplies the remaining wait
        guest_clock += 1.0f / 60.0f; // deliberate fixed step for end-to-end ratio test
        c.pc = observed_addresses[0]; before = c;
        observers[0](&c);
        assert(!memcmp(&before, &c, sizeof c));
        mp4_timing_probe_frame(5836 + i);
        SDL_Event event;
        while (SDL_PollEvent(&event)) if (event.type == SDL_EVENT_QUIT) closed = true;
    }
    assert(closed); // all phases finished and queued the normal close event
    SDL_Quit();
    puts("PASS: off installs none; 45 transparent observers; actual collector completes four synthetic phases and requests normal close");
    return 0;
}
