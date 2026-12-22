// PERF2-02 regression test: address-independent GLSL shader translation and disk cache.
// Verifies:
//  1. GLSL LDG shader uses runtime GMemWin UBO (GMEM_BASE / GMEM_SIZE) with no hardcoded base literal.
//  2. Translating under two different maxwell_gmem_base / maxwell_gmem_size values hits the disk cache
//     and returns byte-for-byte identical GLSL.
//  3. Toggling MP4_TEXB_ARRAY changes the cache key (causes a miss, not stale reuse).
//  4. Corrupt/truncated cache entries are rejected and retranslated cleanly.
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define chdir _chdir
#define mkdir(p, m) _mkdir(p)
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "maxwell/shader.h"

static void set_env_var(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

int main(void) {
    // Isolate disk cache inside a temporary folder under build/
    mkdir("build", 0755);
    mkdir("build/test_shader_cache_tmp", 0755);
    assert(chdir("build/test_shader_cache_tmp") == 0);
    // Clean any prior cache/maxwell/*.bin
    DIR *d = opendir("cache/maxwell");
    if (d) {
        for (struct dirent *e; (e = readdir(d));) {
            if (strstr(e->d_name, ".bin") || !strcmp(e->d_name, "build")) {
                char p[300];
                snprintf(p, sizeof p, "cache/maxwell/%s", e->d_name);
                remove(p);
            }
        }
        closedir(d);
    }

    // Minimal Maxwell compute shader: [sched], LDG.E R0, [R2], EXIT, BRA -8 (self-branch padding)
    uint64_t code[4] = {
        0x0000000000000000ull,
        0xeed4200000070200ull,  // LDG.E (32-bit, wide=1, pred=PT, a=2, d=0)
        0xe30000000007000full,  // EXIT (pred=PT)
        0xe2400fffff870000ull,  // BRA -8 (self-branch padding; ends code_end at i=3)
    };
    ShaderKey key;
    memset(&key, 0, sizeof key);
    key.glsl = 1;

    maxwell_disk_cache = true;
    set_env_var("MP4_TEXB_ARRAY", "1");

    // 1. First translation at base A
    maxwell_gmem_base = 0x0000018000000000ull;
    maxwell_gmem_size = 0x00000000c0000000ull;
    ShaderInfo *s1 = maxwell_translate((const uint8_t *)code, sizeof code, STAGE_COMPUTE, &key);
    if (!s1 || !s1->msl) {
        fprintf(stderr, "translate failed: %s\n", s1 ? s1->error : "(null)");
        return 1;
    }
    assert(s1->uses_gmem);
    assert(strstr(s1->msl, "uniform GMemWin { uvec4 gmem_win_; };") != NULL);
    assert(strstr(s1->msl, "GMEM_BASE") != NULL);
    assert(strstr(s1->msl, "GMEM_SIZE") != NULL);
    assert(strstr(s1->msl, "ulong") == NULL);
    assert(strstr(s1->msl, "18000000000") == NULL);

    uint64_t h = 0, m = 0, bytes = 0;
    maxwell_cache_stats(&h, &m, &bytes);
    assert(h == 0 && m == 1 && bytes > 0);
    printf("  [1/4] PASS: GLSL uses runtime GMemWin UBO (no hardcoded base literal; misses=1, bytes=%llu)\n",
           (unsigned long long)bytes);

    // 2. Second translation at completely different base B and size B -> MUST hit cache!
    maxwell_gmem_base = 0x000002b000000000ull;
    maxwell_gmem_size = 0x00000000d0000000ull;
    ShaderInfo *s2 = maxwell_translate((const uint8_t *)code, sizeof code, STAGE_COMPUTE, &key);
    assert(s2 && s2->msl && strcmp(s1->msl, s2->msl) == 0);
    maxwell_cache_stats(&h, &m, &bytes);
    assert(h == 1 && m == 1);
    printf("  [2/4] PASS: different gmem_base (0x2b000000000 vs 0x18000000000) hit cache (hits=1, misses=1)\n");

    // 3. Changing MP4_TEXB_ARRAY=0 must produce a distinct cache key (miss, not stale hit)
    set_env_var("MP4_TEXB_ARRAY", "0");
    ShaderInfo *s3 = maxwell_translate((const uint8_t *)code, sizeof code, STAGE_COMPUTE, &key);
    assert(s3 && s3->msl);
    maxwell_cache_stats(&h, &m, &bytes);
    assert(h == 1 && m == 2);
    printf("  [3/4] PASS: MP4_TEXB_ARRAY=0 produced distinct cache key (hits=1, misses=2)\n");

    // 4. Corrupt all .bin files on disk and verify clean rejection + retranslation
    d = opendir("cache/maxwell");
    assert(d != NULL);
    int corrupted = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (strstr(e->d_name, ".bin")) {
            char p[300];
            snprintf(p, sizeof p, "cache/maxwell/%s", e->d_name);
            FILE *f = fopen(p, "wb");
            assert(f != NULL);
            fwrite("CORRUPT", 1, 7, f);
            fclose(f);
            corrupted++;
        }
    }
    closedir(d);
    assert(corrupted >= 2);
    set_env_var("MP4_TEXB_ARRAY", "1");
    ShaderInfo *s4 = maxwell_translate((const uint8_t *)code, sizeof code, STAGE_COMPUTE, &key);
    assert(s4 && s4->msl && strcmp(s1->msl, s4->msl) == 0);
    maxwell_cache_stats(&h, &m, &bytes);
    assert(h == 1 && m == 3);
    printf("  [4/4] PASS: corrupted cache entry cleanly rejected and retranslated (hits=1, misses=3)\n");

    maxwell_free(s1);
    maxwell_free(s2);
    maxwell_free(s3);
    maxwell_free(s4);
    printf("PASS: test_shader_cache_key (4/4)\n");
    return 0;
}
