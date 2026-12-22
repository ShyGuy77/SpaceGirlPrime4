// CODE-AUDIT-01E (AUD01-022) host test: the shader cache files survive damage.
//  1. shader_code.bin with a cut-off last entry: the whole entries before it are kept (the file is cut back to
//     them), not wiped; an intact file is left byte for byte.
//  2. A shader record cut off inside a blend value ("B" field, odd hex digit count) is refused, not read past its end.
// Runs in a temporary folder (cache/ is made there); no player files are touched.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define chdir _chdir
#else
#include <unistd.h>
#endif

#include "shader_seen.c"  // (its file-scope helpers are what is tested; -Iruntime/nvn)

// (shader_prep.c's links to the rest of the runtime: not used here; built with shader_prep.c, as test_gfx4_shader_keys)
int g_game_is_la;
bool gpu_feature_on(int feature, const char *env) { (void)feature, (void)env; return false; }
bool renderer_prepare_begin(void) { return false; }
bool renderer_prepare(const ShaderRec *r, const ShaderBlob *vs, const ShaderBlob *fs) { (void)r, (void)vs, (void)fs; return false; }
int renderer_prepare_pending(void) { return 0; }
void renderer_prepare_end(void) {}
size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) { (void)src, (void)srclen, (void)dst, (void)dstlen; return 0; }
void maxwell_cache_stats(uint64_t *hits, uint64_t *misses, uint64_t *bytes) { *hits = *misses = *bytes = 0; }

static long file_size(const char *p) {
    struct stat sb;
    return stat(p, &sb) ? -1 : (long)sb.st_size;
}
static void put_entry(FILE *f, uint64_t hash, uint32_t size) {
    ShaderCodeHdr h = {hash, size, 0, size, 0};
    fwrite(&h, sizeof h, 1, f);
    for (uint32_t i = 0; i < size; i++) fputc((int)(i * 7 + hash) & 255, f);
}

int main(int argc, char **argv) {
    if (argc > 1 && chdir(argv[1])) { printf("FAIL: cannot enter %s\n", argv[1]); return 1; }
    mkdir("cache", 0755);
    // 1a. intact file: untouched
    FILE *f = fopen(SHADER_CODE_FILE, "wb");
    put_entry(f, 0x1111, 64), put_entry(f, 0x2222, 32);
    fclose(f);
    long whole = file_size(SHADER_CODE_FILE);
    code_known_load();
    assert(file_size(SHADER_CODE_FILE) == whole);
    assert(hs_has(&c_known, 0x1111) && hs_has(&c_known, 0x2222));
    printf("  [1/3] PASS: an intact shader_code.bin is kept as it is\n");
    // 1b. last entry cut short (the process ended mid-write): the first two kept, the file cut back to them
    free(c_known.t), c_known = (HSet){0}, c_known_loaded = false;
    f = fopen(SHADER_CODE_FILE, "ab");
    ShaderCodeHdr h = {0x3333, 100, 0, 100, 0};
    fwrite(&h, sizeof h, 1, f);
    fwrite("partial", 1, 7, f);
    fclose(f);
    code_known_load();
    assert(file_size(SHADER_CODE_FILE) == whole);
    assert(hs_has(&c_known, 0x1111) && hs_has(&c_known, 0x2222) && !hs_has(&c_known, 0x3333));
    printf("  [2/3] PASS: a broken tail is cut off and the earlier entries are kept\n");
    // 2. a record cut inside a blend value
    ShaderRec r;
    char rec[2048];
    memset(&r, 0, sizeof r);
    r.kind = 'G', r.vs = 0x1234, r.fs = 0x5678, r.blend_on = 1;
    for (int k = 0; k < 8; k++) r.blend[0][k] = (uint8_t)(k + 1);
    shader_rec_format(&r, rec, sizeof rec);
    char *b = strstr(rec, " B=");
    assert(b);
    ShaderRec back;
    assert(shader_rec_parse(rec, &back));  // (the whole record reads back)
    b[3 + 7] = 0;  // 7 hex digits of the 16: the 4th byte has one digit left
    assert(!shader_rec_parse(rec, &back));
    printf("  [3/3] PASS: a record cut inside its blend value is refused\n");
    return 0;
}
