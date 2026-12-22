// MP4-03C: verified Switch 1 version identities only. No guest address table is ready for boot.
#include "game_addresses.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

const GameAddrs *g_ga;  // Kept NULL: inherited LA/ZA patch addresses are never selected.
static const GameVersion *g_version;
uint8_t g_main_build_id[8];

// These are the first 20 bytes of each 32-byte NSO build ID, confirmed by MP4-01B.
static const GameVersion mp4_versions[] = {
    {"mp4_base_1_0_0", "1.0.0", "E860CBED57B09346C2CB2130C483BB13E5CD2F74", NULL},
    {"mp4_update_1_1_0", "1.1.0", "8275FBE1EC5191C279F3A943AD8524F4BAB087A3", NULL},
};

const GameVersion *game_version_by_build_id(const uint8_t id[20]) {
    if (!id) return NULL;
    char hex[41];
    for (size_t i = 0; i < 20; i++) snprintf(hex + i * 2, 3, "%02X", id[i]);
    hex[40] = 0;
    for (size_t i = 0; i < sizeof mp4_versions / sizeof mp4_versions[0]; i++)
        if (strcmp(hex, mp4_versions[i].build_id) == 0) return &mp4_versions[i];
    return NULL;
}

const GameVersion *game_version_of_main(const char *main_path) {
    if (!main_path) return NULL;
    FILE *f = fopen(main_path, "rb");
    if (!f) return NULL;
    uint8_t h[0x54];
    int good = fread(h, 1, sizeof h, f) == sizeof h && memcmp(h, "NSO0", 4) == 0;
    fclose(f);
    return good ? game_version_by_build_id(h + 0x40) : NULL;
}

const GameVersion *game_version_of(const char *game_dir) {
    if (!game_dir) return NULL;
    char path[1100];
    int n = snprintf(path, sizeof path, "%s/exefs/main", game_dir);
    return n > 0 && (size_t)n < sizeof path ? game_version_of_main(path) : NULL;
}

bool game_files_are_la(const char *game_dir) { (void)game_dir; return false; }

bool game_version_select(const char *game_dir, char *why, size_t why_size) {
    const GameVersion *found = game_version_of(game_dir);
    g_version = found;
    g_ga = NULL;
    memset(g_main_build_id, 0, sizeof g_main_build_id);
    if (found) {
        // Identified does not mean executable: all guest addresses are still provisional.
        snprintf(why, why_size,
                 "MP4-03C verified game %s, but guest addresses and execution are not boot-validated; boot disabled",
                 found->label);
    } else {
        snprintf(why, why_size, "MP4-03C unknown or unreadable Switch 1 main; boot disabled");
    }
    // MP4-04F: developer opt-in for the real boot path (window, Vulkan, services). The normal launcher keeps it off.
    const char *dev = getenv("MP4_DEV_BOOT");
    if (found && dev && !strcmp(dev, "1")) {
        for (int i = 0; i < 8; i++) {
            unsigned b = 0;
            sscanf(found->build_id + i * 2, "%2X", &b);
            g_main_build_id[i] = (uint8_t)b;
        }
        // The inherited Link's Awakening overlays and hooks (pacer, inventory / pets / tracker overlays, widescreen...)
        // read GA(...) every frame, and g_ga NULL crashed them (NULL + field offset). Metroid has no such table: every
        // field points at one zeroed host block instead, so those reads see 0 ("nothing there") and their writes land
        // there - never in the game's memory (the block is outside the guest window).
        static uint8_t mp4_ga_scratch[1 << 20] __attribute__((aligned(4096)));
        static GameAddrs mp4_ga;
        uint64_t *field = (uint64_t *)&mp4_ga;
        for (size_t i = 0; i < sizeof mp4_ga / sizeof *field; i++) field[i] = (uint64_t)(uintptr_t)mp4_ga_scratch;
        g_ga = &mp4_ga;
        LOG("[mp4] MP4_DEV_BOOT: booting %s with provisional addresses (legacy address table -> zeroed scratch)\n",
            found->label);
        return true;
    }
    return false;
}
const GameVersion *game_version(void) { return g_version; }
