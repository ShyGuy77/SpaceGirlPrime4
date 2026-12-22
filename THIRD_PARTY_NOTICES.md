# Third-party notices

MP4ReCOMP's own code is under the [MIT License](LICENSE). This file lists the third-party components in this
repository and the libraries the program uses, with their licenses. Full license texts are kept next to each
component where it has its own folder; the two components built into source files without a folder of their own
have their notices in full below. (CODE-AUDIT-01E, AUD01-003.)

## In this repository

| Component | Where | License | License text |
|---|---|---|---|
| LAS Recomp (the recompiler, runtime, renderers and shader translator this project is built on) | whole tree | MIT, © 2026 Peiikai | [LICENSE](LICENSE) |
| Dear ImGui | `third_party/imgui/` | MIT, © 2014-2025 Omar Cornut | `third_party/imgui/LICENSE.txt` |
| stb_image | `third_party/stb/stb_image.h` | MIT or public domain (your choice) | at the end of `stb_image.h` |
| SMAA (shader and lookup textures) | `third_party/smaa/` | MIT, © 2013 Jorge Jimenez et al. | `third_party/smaa/LICENSE.txt` |
| AMD FidelityFX Super Resolution 2.2 | `third_party/fsr2/` | MIT, © 2022-2023 Advanced Micro Devices, Inc. | `third_party/fsr2/LICENSE.txt` |
| AMD FidelityFX SDK 2.4.0 API headers (FSR 3.1 through the AMD loader) | `third_party/ffx-api/` | MIT, © Advanced Micro Devices, Inc. | `third_party/ffx-api/LICENSE.txt` |
| AMD FidelityFX Super Resolution 1 (EASU / RCAS, adapted as GLSL) | `runtime/nvn/vulkan/shaders.c` | MIT, © 2021 Advanced Micro Devices, Inc. | [below](#amd-fidelityfx-super-resolution-1) |
| XeGTAO (ambient occlusion, adapted as GLSL) | `runtime/nvn/vulkan/shaders.c` | MIT, © 2016-2021 Intel Corporation | [below](#xegtao) |
| PrimeRecomp (the NGX bridge and its interface, adapted) | `runtime/nvn/ngx/mp4_ngx.cpp`, `runtime/nvn/mp4_ngx.h` | MIT, © 2026 Peiikai, © 2026 PrimeRecomp contributors | `runtime/nvn/ngx/LICENSE-PrimeRecomp.txt` |
| Runtime shim for the NGX bridge (written for MP4ReCOMP, clean room) | `runtime/nvn/ngx/msvc_rt_shim.cpp` | MIT, © 2026 MP4ReCOMP Contributors | in the file; how it was written: `runtime/nvn/ngx/msvc_rt_shim-PROVENANCE.md` |
| PERF2-06 frame timing (written for MP4ReCOMP after the design of metroid-prime-4-recomp, which credits totk-pc-recomp and MacNativeGames) | `runtime/mp4_realtime.c`, `tools/mp4_timing_patches.py` | MIT, © 2026 Jeff Aigner, © 2026 Valiantsin Dzerakh, © 2026 MacNativeGames contributors | `docs/MP4ReCOMP_PERF2_Timing_Provenance.md` |
| Vulkan headers 1.4.363 | `third_party/vulkan-headers/` | Apache 2.0 or MIT, © The Khronos Group Inc. | `third_party/vulkan-headers/LICENSE`, `tools/release/licenses/Apache-2.0.txt` |
| Ryujinx (inherited from LAS Recomp) | `third_party/ryujinx/` | MIT, © Ryujinx Team and Contributors | `third_party/ryujinx/LICENSE.txt` |
| Science Gothic, Exo 2, Baloo 2, BIZ UDPGothic fonts | `third_party/fonts/<name>/` | SIL Open Font License 1.1 | `third_party/fonts/<name>/OFL.txt` |
| DejaVu fonts | `third_party/fonts/DejaVu/` | Bitstream Vera / DejaVu free license | `third_party/fonts/DejaVu/LICENSE` |

Not in this repository (inherited from LAS Recomp, unused, and under licenses that don't fit an MIT tree): `third_party/ooz/` (GPL 3.0+)
and `third_party/LAS-Randomizer/` (the Link's Awakening randomizer and its GPL helper tools).

## Libraries the program uses (not in this repository)

These come from MSYS2's UCRT64 packages (https://packages.msys2.org links each package's source) or from their
vendors, and keep their own licenses: SDL 3 (zlib) with GNU libiconv (LGPL 2.1+), FFmpeg (LGPL 2.1+ when built with
`make deps-windows`; MSYS2's stock build is GPL 3.0 and never goes into a release), shaderc / glslang / SPIRV-Tools (Apache 2.0), Vulkan Memory Allocator
(MIT), the GCC runtime (GPL 3.0 with the GCC Runtime Library Exception), winpthreads (MIT / BSD).

Prepare (on the player's PC) runs LLVM-MinGW (clang / LLD: Apache 2.0 with LLVM exceptions; MinGW-w64 runtime) and
Python with capstone (BSD 3-clause), unicorn (GPL 2.0; Python bindings BSD) and lz4 (BSD), each a separate program or
package. A release brings them along; a development copy uses MSYS2's.

What a release contains, with its license texts, is in `tools/release/`: `THIRD_PARTY_NOTICES.md` and `SOURCES.md` (the
editions for the download), `licenses/`, `downloads.json` (where the tools and the source archives come from, FFmpeg's
configure line) and `release-allowlist.txt` (every file with its SHA-256 and license). The source code of FFmpeg,
libiconv and Unicorn goes into a second ZIP next to the download. Both are made by `tools/mp4inspect/mp4_make_release.py`.

Optional upscalers, loaded at run time when present and never part of this repository:
- **DLAA: no NVIDIA software is in this repository or in a release.** The player can set up the module in the start
  screen: after they accept the NVIDIA RTX SDKs License, `tools/mp4inspect/mp4_dlaa_module.py` gets NVIDIA's DLSS SDK files
  from NVIDIA's GitHub and builds `mp4_ngx_bridge.dll` on their PC. That DLL holds NVIDIA's library and is under NVIDIA's
  terms, like `nvngx_dlss.dll`: don't pass either on. MP4ReCOMP is not affiliated with or endorsed by NVIDIA. NVIDIA and
  DLSS are trademarks of NVIDIA Corporation.
- AMD FidelityFX runtime DLLs (`amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_upscaler_vk.dll`): AMD's license; a release
  carries them unchanged, with that license.

## AMD FidelityFX Super Resolution 1

```
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

Source: https://github.com/GPUOpen-Effects/FidelityFX-FSR

## XeGTAO

```
MIT License

Copyright (C) 2016-2021, Intel Corporation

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
```

Source: https://github.com/GameTechDev/XeGTAO
