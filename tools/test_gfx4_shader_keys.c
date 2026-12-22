// GFX4 regression test (MP4-0.2.x black bursts): the two shader-key fixes.
//  1. A shader key's stencil / integer texture slot bits for slots the shader never samples change nothing in the
//     translation (what the slot mask in vulkan/exec.c relies on to leave them out of the program key).
//  2. A record's depth clamp (" z=1") survives the text form; a record without it keeps the old line byte for byte,
//     and an old line (no z field) reads back as clamp 0.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "maxwell/shader.h"
#include "shader_prep.h"

// (shader_prep.c's links to the rest of the runtime: not used here)
int g_game_is_la;
bool gpu_feature_on(int feature, const char *env) { (void)feature, (void)env; return false; }
bool renderer_prepare_begin(void) { return false; }
bool renderer_prepare(const ShaderRec *r, const ShaderBlob *vs, const ShaderBlob *fs) { (void)r, (void)vs, (void)fs; return false; }
int renderer_prepare_pending(void) { return 0; }
void renderer_prepare_end(void) {}
size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) { (void)src, (void)srclen, (void)dst, (void)dstlen; return 0; }
bool shader_seen_on(void) { return false; }
void shader_seen_note(const ShaderRec *r) { (void)r; }
bool shader_seen_shipped(const char *line) { (void)line; return false; }
char *shader_seen_read(uint64_t *file_game) { (void)file_game; return NULL; }
void shader_seen_prep_done(uint64_t game, const char *keep) { (void)game, (void)keep; }

int main(void) {
    // 1. No texture sampled: every slot bit is an unsampled slot.
    uint64_t code[4] = {
        0x0000000000000000ull,
        0xeed4200000070200ull,  // LDG.E
        0xe30000000007000full,  // EXIT
        0xe2400fffff870000ull,  // BRA -8
    };
    maxwell_disk_cache = false;
    maxwell_gmem_base = 0x0000018000000000ull, maxwell_gmem_size = 0x00000000c0000000ull;
    ShaderKey k0, k1;
    memset(&k0, 0, sizeof k0), k0.glsl = 1;
    k1 = k0, k1.stencil_slots = 0xffffffffu, k1.sint_slots = 0x0000ff00u;
    ShaderInfo *a = maxwell_translate((const uint8_t *)code, sizeof code, STAGE_COMPUTE, &k0);
    ShaderInfo *b = maxwell_translate((const uint8_t *)code, sizeof code, STAGE_COMPUTE, &k1);
    assert(a && a->msl && b && b->msl);
    assert(!strcmp(a->msl, b->msl));
    assert(a->ntex == 0 && b->ntex == 0);
    printf("  [1/2] PASS: unsampled slot bits leave the translation unchanged\n");

    // 2. The record's text form
    ShaderRec r;
    memset(&r, 0, sizeof r);
    r.kind = 'G', r.vs = 0x1122334455667788ull, r.fs = 0x8877665544332211ull, r.topo = 2, r.poly_fill = 1;
    char plain[2048], clamped[2048];
    shader_rec_format(&r, plain, sizeof plain);
    assert(!strstr(plain, " z="));
    ShaderRec back;
    assert(shader_rec_parse(plain, &back) && back.zclamp == 0);
    r.zclamp = 1;
    shader_rec_format(&r, clamped, sizeof clamped);
    assert(strstr(clamped, " z=1") && !strncmp(clamped, plain, strlen(plain)));
    assert(shader_rec_parse(clamped, &back) && back.zclamp == 1 && back.vs == r.vs && back.fs == r.fs);
    printf("  [2/2] PASS: depth clamp round-trips; lines without it are unchanged\n");
    maxwell_free(a), maxwell_free(b);
    printf("PASS: test_gfx4_shader_keys (2/2)\n");
    return 0;
}
