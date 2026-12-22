// PERF2-04 regression test: bit-exact equivalence between full-surface deswizzle / ASTC decode
// and the parallel strip-sliced row deswizzle + L1 row-buffered ASTC decode path.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "astc.h"
#include "tegra.h"

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t rng_u32(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}

static void fill_random(uint8_t *buf, size_t n) {
    for (size_t i = 0; i < n; i += 4) {
        uint32_t v = rng_u32();
        size_t rem = n - i < 4 ? n - i : 4;
        memcpy(buf + i, &v, rem);
    }
}

static uint64_t swizzled_bytes(uint32_t wb, uint32_t hb, uint32_t bpb, uint32_t bh_log2) {
    uint32_t gob_rows = 8u << bh_log2;
    uint64_t width_gobs = ((uint64_t)wb * bpb + 63) / 64;
    uint64_t block_rows = (hb + gob_rows - 1) / gob_rows;
    return width_gobs * 512ull * (1ull << bh_log2) * block_rows;
}

static void test_deswizzle_rows_equivalence(void) {
    static const struct { uint32_t wb, hb, bpb, bh_log2, strip; } cases[] = {
        {64, 64, 16, 4, 7},
        {36, 36, 16, 2, 5},   // 180x180 at 5x5 ASTC (MP4 UI icon case!)
        {129, 65, 8, 3, 8},   // odd BC1 dimensions
        {17, 19, 4, 1, 3},    // RGBA8 odd dimensions
        {256, 256, 16, 4, 16},
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        uint32_t wb = cases[c].wb, hb = cases[c].hb, bpb = cases[c].bpb;
        uint32_t bh = cases[c].bh_log2, strip = cases[c].strip;
        uint64_t src_sz = swizzled_bytes(wb, hb, bpb, bh);
        uint64_t dst_sz = (uint64_t)wb * hb * bpb;
        uint8_t *src = malloc(src_sz);
        uint8_t *ref = calloc(1, dst_sz);
        uint8_t *got = calloc(1, dst_sz);
        assert(src && ref && got);
        fill_random(src, src_sz);

        tegra_deswizzle(src, ref, wb, hb, 1, bpb, bh, 0);
        uint32_t row = wb * bpb;
        for (uint32_t y0 = 0; y0 < hb; y0 += strip) {
            uint32_t yc = hb - y0 < strip ? hb - y0 : strip;
            tegra_deswizzle_rows(src, got + (uint64_t)y0 * row, wb, hb, y0, yc, 0, bpb, bh, 0);
        }
        assert(memcmp(ref, got, dst_sz) == 0);
        free(src);
        free(ref);
        free(got);
    }
    printf("  [1/2] PASS: tegra_deswizzle_rows bit-identical across 5 block-linear layouts (incl. 180x180 UI)\n");
}

static void test_astc_strip_decode_equivalence(void) {
    static const struct { uint32_t w, h, bw, bh; bool srgb; uint32_t bh_log2; } cases[] = {
        {256, 256, 4, 4, false, 4},
        {180, 180, 5, 5, true,  2},  // MP4 180x180 5x5 sRGB UI icon
        {513, 257, 6, 6, false, 3},  // non-multiple of block size
        {333, 199, 8, 8, true,  2},  // non-multiple of 8x8 sRGB
        {190, 130, 12, 12, false, 1},
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        uint32_t w = cases[c].w, h = cases[c].h, bw = cases[c].bw, bh = cases[c].bh;
        uint32_t wb = (w + bw - 1) / bw, hb = (h + bh - 1) / bh;
        uint32_t bh_log2 = cases[c].bh_log2;
        bool srgb = cases[c].srgb;
        uint64_t src_sz = swizzled_bytes(wb, hb, 16, bh_log2);
        uint64_t rgba_sz = (uint64_t)w * h * 4;

        uint8_t *swiz = malloc(src_sz);
        uint8_t *blocks = malloc((uint64_t)wb * hb * 16);
        uint8_t *ref_rgba = calloc(1, rgba_sz);
        uint8_t *got_rgba = calloc(1, rgba_sz);
        uint8_t *t_blk = malloc((size_t)wb * 16);
        uint8_t *t_out = malloc((size_t)w * bh * 4);
        assert(swiz && blocks && ref_rgba && got_rgba && t_blk && t_out);
        fill_random(swiz, src_sz);
        // Also seed valid void-extent / solid-color ASTC blocks mixed with random blocks
        for (size_t off = 0; off + 16 <= src_sz; off += 64) {
            // ASTC void-extent constant color block header (0xFDFC3)
            static const uint8_t solid[16] = {
                0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                0x40, 0x40, 0x80, 0x80, 0xC0, 0xC0, 0xFF, 0xFF
            };
            memcpy(swiz + off, solid, 16);
        }

        // Reference: full deswizzle + full astc_decode_ldr
        tegra_deswizzle(swiz, blocks, wb, hb, 1, 16, bh_log2, 0);
        astc_decode_ldr(blocks, w, h, bw, bh, srgb, ref_rgba);

        // PERF2-04 strip path: 1 block-row deswizzle + row-buffered astc_decode_ldr + contiguous copy
        for (uint32_t y = 0; y < hb; y++) {
            tegra_deswizzle_rows(swiz, t_blk, wb, hb, y, 1, 0, 16, bh_log2, 0);
            uint32_t py = y * bh;
            uint32_t ch = h - py < bh ? h - py : bh;
            astc_decode_ldr(t_blk, w, ch, bw, bh, srgb, t_out);
            memcpy(got_rgba + (uint64_t)py * w * 4, t_out, (size_t)ch * w * 4);
        }

        assert(memcmp(ref_rgba, got_rgba, rgba_sz) == 0);
        free(swiz);
        free(blocks);
        free(ref_rgba);
        free(got_rgba);
        free(t_blk);
        free(t_out);
    }
    printf("  [2/2] PASS: strip-sliced ASTC deswizzle + L1 row decode bit-identical across 4x4/5x5/6x6/8x8/12x12 UNORM & sRGB\n");
}

int main(void) {
    test_deswizzle_rows_equivalence();
    test_astc_strip_decode_equivalence();
    printf("PASS: test_tex_stream_unpack (2/2)\n");
    return 0;
}
