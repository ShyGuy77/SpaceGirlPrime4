// QA-002 unit tests: verify NvnTextureView fits the 16-byte Switch NVN 55 guest struct
// without overwriting adjacent stack frame records ([x29, x30]) or adjacent heap fields.
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvn/nvn.h"

// Reproduces MP4 f_70001d6644 stack layout: NVNtextureView at x29 - 0x10 right below saved [x29, x30].
typedef struct {
    NvnTextureView view;
    uint64_t saved_x29;
    uint64_t saved_x30;
} StackFrameLayout;

// Reproduces MP4 texture object layout (xr_28 + 0x48): 16-byte NVNtextureView followed by a 0x12000xxx handle.
typedef struct {
    NvnTextureView view;
    uint32_t handle_id;
    uint32_t trailing_flags;
    uint64_t trailing_ptr;
} HeapObjectLayout;

_Static_assert(sizeof(NvnTextureView) == 16, "NvnTextureView must be exactly 16 bytes");
_Static_assert(offsetof(StackFrameLayout, saved_x29) == 0x10, "saved_x29 must sit at +0x10");
_Static_assert(offsetof(HeapObjectLayout, handle_id) == 0x10, "handle_id must sit at +0x10");

static void test_stack_frame_not_corrupted(void) {
    StackFrameLayout f;
    memset(&f, 0xCC, sizeof f);
    f.saved_x29 = 0x000000720d3f9fe0ull;
    f.saved_x30 = 0x00000070001d6254ull;

    nvn_tview_set_defaults(&f.view);
    assert(f.saved_x29 == 0x000000720d3f9fe0ull);
    assert(f.saved_x30 == 0x00000070001d6254ull);

    nvn_tview_set_levels(&f.view, 2, 5);
    nvn_tview_set_layers(&f.view, 3, 12);
    nvn_tview_set_format(&f.view, 0x9C);
    nvn_tview_set_swizzle(&f.view, 2, 3, 4, 5);
    nvn_tview_set_ds_mode(&f.view, 1);
    nvn_tview_set_target(&f.view, 4);

    assert(f.saved_x29 == 0x000000720d3f9fe0ull);
    assert(f.saved_x30 == 0x00000070001d6254ull);
}

static void test_round_trip_and_copy_with_heap_neighbor(void) {
    HeapObjectLayout src;
    memset(&src, 0xAA, sizeof src);
    src.handle_id = 0x12000ef0u;
    src.trailing_flags = 0xdeadbeefu;
    src.trailing_ptr = 0x000000730b4d1e58ull;

    nvn_tview_set_defaults(&src.view);
    nvn_tview_set_levels(&src.view, 1, 7);
    nvn_tview_set_layers(&src.view, 0, 2048);
    nvn_tview_set_format(&src.view, 0x35);
    nvn_tview_set_swizzle(&src.view, 5, 4, 3, 2);
    nvn_tview_set_ds_mode(&src.view, 1);
    nvn_tview_set_target(&src.view, 1);

    // Adjacent heap fields must remain completely untouched.
    assert(src.handle_id == 0x12000ef0u);
    assert(src.trailing_flags == 0xdeadbeefu);
    assert(src.trailing_ptr == 0x000000730b4d1e58ull);

    // Copy through the getters/setters (same pattern as MP4 f_70001d6e60) into a stack frame layout.
    StackFrameLayout dst;
    dst.saved_x29 = 0x000000720d3fa100ull;
    dst.saved_x30 = 0x0000007000338210ull;
    nvn_tview_set_defaults(&dst.view);

    int32_t lv0 = -1, nlv = -1, ly0 = -1, nly = -1;
    uint32_t fmt = 0, tgt = 0, ds = 0, sw[4] = {0};

    assert(nvn_tview_get_levels(&src.view, &lv0, &nlv) == 1 && lv0 == 1 && nlv == 7);
    nvn_tview_set_levels(&dst.view, (uint32_t)lv0, (uint32_t)nlv);

    assert(nvn_tview_get_layers(&src.view, &ly0, &nly) == 1 && ly0 == 0 && nly == 2048);
    nvn_tview_set_layers(&dst.view, (uint32_t)ly0, (uint32_t)nly);

    assert(nvn_tview_get_format(&src.view, &fmt) == 1 && fmt == 0x35);
    nvn_tview_set_format(&dst.view, fmt);

    assert(nvn_tview_get_swizzle(&src.view, &sw[0], &sw[1], &sw[2], &sw[3]) == 1);
    assert(sw[0] == 5 && sw[1] == 4 && sw[2] == 3 && sw[3] == 2);
    nvn_tview_set_swizzle(&dst.view, sw[0], sw[1], sw[2], sw[3]);

    assert(nvn_tview_get_ds_mode(&src.view, &ds) == 1 && ds == 1);
    nvn_tview_set_ds_mode(&dst.view, ds);

    // Must read the real target (1), NOT the adjacent handle_id (0x12000ef0)!
    assert(nvn_tview_get_target(&src.view, &tgt) == 1 && tgt == 1);
    nvn_tview_set_target(&dst.view, tgt);

    assert(dst.saved_x29 == 0x000000720d3fa100ull);
    assert(dst.saved_x30 == 0x0000007000338210ull);

    // Views must compare equal despite completely different bytes at +0x10..+0x1F.
    assert(nvn_tview_compare(&src.view, &dst.view) == 1);

    // Changing any field makes compare return 0.
    nvn_tview_set_target(&dst.view, 2);
    assert(nvn_tview_compare(&src.view, &dst.view) == 0);
}

static void test_defaults_and_null_out_ptrs(void) {
    NvnTextureView v;
    memset(&v, 0xFF, sizeof v);
    nvn_tview_set_defaults(&v);
    assert(v.setmask == 0 && v.pad == 0);
    assert(nvn_tview_get_levels(&v, NULL, NULL) == 0);
    assert(nvn_tview_get_layers(&v, NULL, NULL) == 0);
    assert(nvn_tview_get_format(&v, NULL) == 0);
    assert(nvn_tview_get_swizzle(&v, NULL, NULL, NULL, NULL) == 0);
    assert(nvn_tview_get_ds_mode(&v, NULL) == 0);
    assert(nvn_tview_get_target(&v, NULL) == 0);
}

int main(void) {
    test_stack_frame_not_corrupted();
    test_round_trip_and_copy_with_heap_neighbor();
    test_defaults_and_null_out_ptrs();
    printf("PASS: test_nvn_texture_view (3/3)\n");
    return 0;
}
