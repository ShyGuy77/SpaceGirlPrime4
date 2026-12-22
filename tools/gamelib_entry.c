// Game-code module table: generated locally, never distributed in the Windows app.
#include "gamelib.h"
#define MODULE_TABLE(m) extern const uint64_t m##_fn_addrs[], m##_fn_count; extern const GuestFn m##_fn_ptrs[];
MODULE_TABLE(main)
MODULE_TABLE(sdk)
MODULE_TABLE(subsdk0)

GAMELIB_EXPORT const GameLibTables *lasgame_tables(void) {
    static const GameLibModule modules[GAMELIB_MAX_MODULES] = {
        {"main", main_fn_addrs, main_fn_ptrs, &main_fn_count},
        {"sdk", sdk_fn_addrs, sdk_fn_ptrs, &sdk_fn_count},
        {"subsdk0", subsdk0_fn_addrs, subsdk0_fn_ptrs, &subsdk0_fn_count}
    };
    static const GameLibTables tables = {GAMELIB_ABI, GAMELIB_ID, GAMELIB_MAX_MODULES, modules};
    return &tables;
}
