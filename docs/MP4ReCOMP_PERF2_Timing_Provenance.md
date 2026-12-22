# PERF2-06 timing provenance and experiment boundary

Run 108 (2026-12-10) measured scheduler/transform clock rates of 0.997616,
0.749983, 0.499997 and 0.998441 seconds per wall second at approximately
60 / 45 / 30 / 60 presents per second. These are clock measurements, not full
physics, movement, camera or audio validation. Run 109 is pending owner execution.

Research reference: local, read-only `metroid-prime-4-recomp`, commit
`7a148ef6d603a559ec598b55c675b587d55f5f61`, `runtime/frame_rate.c`,
`recomp/patches-v131072.txt` and root `LICENSE`. The reference is MIT, Copyright
(c) 2026 Jeff Aigner. Its frame_rate.c credits the five-display-interval average,
step cap and gap reset to MIT `totk-pc-recomp` frame_rate.c at
`c944f9f94520874f2a669add30dd08d29ee9f7b5`, Copyright (c) 2026 Valiantsin Dzerakh,
which credits MacNativeGames game_patches.c at `ebe621d`, Copyright (c) 2026
MacNativeGames contributors. No other reference repository was used here.

The implementation in `runtime/mp4_realtime.{c,h}` and
`tools/mp4_timing_patches.py` was written for this runtime. It uses that design
and two researched instruction sites, independently checked against the owner's
private v1.1.0 NSO. Unlike the reference's patch page and 24 rewritten address
pairs, this experiment updates the original mapped two-float data pair. The
24 accepted generated readers keep their live guest loads. The separate shared
1/60 constant is left intact; only the transform-cache load receives half-step.
The two scalar replacements preserve original register and NZCV effects, so
existing flag fusion and register promotion remain available. Exact words and
original pair data are checked before activation. Guard failure retains original
behavior. Generator hooks are included in GAMELIB_ID; ABI headers and O1 flags
are unchanged. Hooks return original bits with MP4_REALTIME off (the default).

This file carries the MIT notice for the credited design lineage:

MIT License

Copyright (c) 2026 Jeff Aigner
Copyright (c) 2026 Valiantsin Dzerakh
Copyright (c) 2026 MacNativeGames contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
