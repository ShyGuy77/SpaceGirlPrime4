// PERF2-09b: MP4's camera motion between frames, for the temporal upscalers' motion vectors (mp4_upscale.h).
//
// MP4 hands each scene draw a camera-relative matrix (vertex constant buffer 3, floats 0-15, column-major):
//   - "camera-origin" draws (sky, world chunks around the eye): PR = projection x view rotation; its translation
//     column is (0, 0, z, 0).
//   - object draws: PR x T(object - camera) x model; the translation column is PR x (object - camera, 1).
// So PR^-1 x (an object's translation column) = (object - camera, 1). For an object that does not move, that vector
// changes between frames by exactly (previous camera - current camera): the camera's own motion. Matching the same
// draws in two consecutive frames and taking the median change gives the camera delta; moving objects (enemies, the
// arm cannon, which is drawn camera-locked with its own projection) are outliers. With PR of both frames and the
// delta, a pixel's depth gives its position now and where it was on screen in the last frame (exec.c mp4_mv_pass).
//
// PERF2-09e: moving draws ("movers": the arm cannon, drawn camera-locked with its own projection; enemies; doors) do
// not move like the camera. A matched draw whose matrix differs from the one the camera's motion alone predicts is a
// mover: its object-space box (from the vertices the draw uses: attribute 0, a float position) and its matrices now and
// last frame go to the motion vector pass, which gives a pixel whose depth falls inside a mover's box that mover's
// motion instead of the camera's. MP4_MV_MOVERS=0: camera motion only (09d's vectors).
//
// Off unless MP4_MV=1 (motion vectors) or MP4_MV_DEBUG=1 (also a colour overlay of the motion over the scene),
// with MP4_UPSCALE naming a provider. Test-only: nothing changes on screen without MP4_MV_DEBUG.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define MP4CAM_MAX_MOVERS 32

// A draw's mesh, for its object-space box: attribute 0's vertex buffer (guest address, size, stride, format, offset)
// and what the draw reads of it (indexed: index buffer, type 0/1/2 = 8/16/32-bit, count, base vertex; else first, count)
typedef struct Mp4CamMesh {
    uint64_t vaddr, vsize, iaddr;
    uint32_t stride, off, fmt, itype, count, first;
    int32_t base;
    bool indexed;
} Mp4CamMesh;

// One mover for the motion vector pass (std140: 48 floats): clip -> object space now, object -> last frame's clip,
// its box (padded), the clip-space rectangle its box covers now (x0, y0, x1, y1), its depth range (zn, zf) and kind
typedef struct Mp4Mover {
    float inv_cur[16], prev[16], lo[4], hi[4], rect[4], zr[4];  // zr: zn, zf, kind (0 first-person, 1 moving), 0
} Mp4Mover;

typedef struct Mp4CamSolve {
    bool valid;            // camera motion known: motion vectors can be made this frame
    bool reset;            // no usable last frame (first frame, a skipped frame, a cut): history should restart
    const char *why;       // when not valid: a short, fixed reason
    float inv_cur[16];     // this frame's PR^-1 (clip -> camera-relative position), column-major
    float prev[16];        // the last frame's PR, column-major
    float delta[3];        // camera-relative position now - then, for static points (= last camera - this camera)
    int matches, inliers;  // draws found in both frames, and those that agree with the delta
    int nmovers;           // PERF2-09e: draws moving unlike the camera, with a box (largest on screen first)
    Mp4Mover movers[MP4CAM_MAX_MOVERS];
} Mp4CamSolve;

int mp4_mv_mode(void);  // 0 off, 1 motion vectors, 2 motion vectors and the debug overlay (cached)

// A scene draw (exec.c mp4_upscale_hook): frame, the colour target it draws into, its vertex constant buffer 3
// (at least 16 floats), a key naming the draw (vertex shader, vertex buffer); repeats in a frame are numbered.
// mesh (NULL: no box, e.g. instanced) and the draw's depth range (PERF2-09e).
void mp4cam_draw(uint64_t frame, const void *target, const float *m, uint64_t key, const Mp4CamMesh *mesh, float zn, float zf);
// At the tone-map draw: the camera motion from the last frame to this one, from the draws into this frame's scene
// image, and its movers (render extent w x h: their size on screen). Always fills *out; returns out->valid.
bool mp4cam_solve(uint64_t frame, const void *scene, uint32_t w, uint32_t h, Mp4CamSolve *out);
// The pixels the motion vector pass gave each mover of a frame's solve (read back later): kind per mover, counts
void mp4cam_mover_pixels(const uint8_t *kind, const uint32_t *pixels, int n);
// PERF2-10a: the scene camera's near / far planes and vertical field of view (radians), from the latest camera matrix
// seen by mp4cam_solve. False: none understood yet.
bool mp4cam_lens(float *zn, float *zf, float *fov_y);
void mp4cam_log_totals(const char *when);  // the solve counts and failure reasons (mp4_upscale_shutdown)
