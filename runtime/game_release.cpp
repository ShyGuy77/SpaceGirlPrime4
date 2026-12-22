// MP4-00C: user-facing game release labels are disabled until MP4-01
// verifies main build IDs and main.npdm hashes. Never display legacy LA IDs.
#include "game_addresses.h"

extern "C" const char *game_release_label(const char *exefs_dir, char *buf, size_t size) {
    (void)exefs_dir;
    (void)buf;
    (void)size;
    return nullptr;
}
