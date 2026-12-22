#pragma once
#include "maxwell/shader.h"

// Only tex_slot() consults the two 32-bit masks. A TEX.B resolved through c2
// also has a tex[] entry. A uniform-block array has its own descriptor type.
// Fail closed for incomplete metadata or non-standard handle offsets.
static inline uint32_t gfx5_bound_mask(const ShaderInfo *si) {
    if (!si || !si->msl || si->error[0] || si->ntex < 0 || si->ntex > 31 || si->nbtex > BTEX_MAX) return UINT32_MAX;
    uint32_t mask = 0;
    for (int i = 0; i < si->ntex; ++i) {
        uint32_t off = si->tex[i].handle_offset;
        if (off < 0x20 || off >= 0x120 || (off & 7)) return UINT32_MAX;
        mask |= UINT32_C(1) << ((off - 0x20) / 8);
    }
    return mask;
}
