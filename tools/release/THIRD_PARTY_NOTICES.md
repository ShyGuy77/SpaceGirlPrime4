# Third-party notices

This file is for the Windows download of MP4ReCOMP. MP4ReCOMP's own code is under the MIT License (`LICENSE.txt`).
Everything else in this folder is listed here; the full license texts are in `licenses/` unless another place is named.
`release-manifest.json` gives the license of every single file. Where to get the source code: `SOURCES.md`.

## No NVIDIA software

This download contains no NVIDIA software: no `nvngx_dlss.dll`, no `mp4_ngx_bridge.dll`, and no file of NVIDIA's DLSS
SDK. The optional DLAA module is made on the player's own PC, after the player accepts the NVIDIA RTX SDKs License, from
files that come from NVIDIA's GitHub. What is included for that is MP4ReCOMP's own source code in
`prepare/src/runtime/nvn/`:

- `ngx/mp4_ngx.cpp`, `mp4_ngx.h`: adapted from PrimeRecomp (below).
- `ngx/msvc_rt_shim.cpp`: MIT, © 2026 MP4ReCOMP Contributors. Written from scratch for this project ("clean room") from
  Microsoft's public documentation and a list of function names. No existing implementation was copied or consulted,
  and no NVIDIA or Microsoft binary was opened for it.

MP4ReCOMP is not affiliated with or endorsed by NVIDIA. NVIDIA and DLSS are trademarks of NVIDIA Corporation.

## In mp4recomp.exe

| Component | License | Text |
|---|---|---|
| LAS Recomp and ZA Recomp (the recompiler, runtime and renderer this is built on) | MIT, © 2026 Peiikai | `LICENSE.txt` |
| PrimeRecomp (the interface to the DLAA module) | MIT, © 2026 Peiikai, © 2026 PrimeRecomp contributors | `licenses/PrimeRecomp.txt` |
| Dear ImGui | MIT, © 2014-2025 Omar Cornut | `licenses/imgui.txt` |
| stb_image | MIT, © 2017 Sean Barrett | `licenses/stb_image.txt` |
| SMAA | MIT, © 2013 Jorge Jimenez et al. | `licenses/SMAA.txt` |
| AMD FidelityFX Super Resolution 1 | MIT, © 2021 Advanced Micro Devices, Inc. | `licenses/FSR1.txt` |
| AMD FidelityFX Super Resolution 2.2 | MIT, © 2022-2023 Advanced Micro Devices, Inc. | `licenses/FSR2.txt` |
| AMD FidelityFX SDK 2.4.0 API headers | MIT, © Advanced Micro Devices, Inc. | `licenses/ffx-api.txt` |
| XeGTAO | MIT, © 2016-2021 Intel Corporation | `licenses/XeGTAO.txt` |
| Vulkan Memory Allocator | MIT, © 2017-2026 Advanced Micro Devices, Inc. | `licenses/VulkanMemoryAllocator.txt` |
| Ryujinx (parts inherited from LAS Recomp) | MIT, © Ryujinx Team and Contributors | `licenses/Ryujinx.txt` |
| Frame timing (written for MP4ReCOMP after the design of metroid-prime-4-recomp, totk-pc-recomp and MacNativeGames) | MIT, © 2026 Jeff Aigner, © 2026 Valiantsin Dzerakh, © 2026 MacNativeGames contributors | `licenses/frame-timing.txt` |
| Vulkan headers | Apache 2.0 or MIT (used under Apache 2.0), © The Khronos Group Inc. | `licenses/Vulkan-Headers.txt`, `licenses/Apache-2.0.txt` |
| MinGW-w64 runtime | permissive licenses | `licenses/MinGW-w64-runtime.txt` |

## Libraries next to the program

| Files | Component | License | Text |
|---|---|---|---|
| `avcodec-63.dll`, `avformat-63.dll`, `avutil-61.dll`, `swscale-10.dll` | FFmpeg 9.0.2 | LGPL 2.1 or later | `licenses/FFmpeg-LGPL-2.1.txt`, `licenses/FFmpeg-LICENSE.md` |
| `libiconv-2.dll` | GNU libiconv 1.19 | LGPL 2.1 or later | `licenses/libiconv-LGPL-2.1.txt` |
| `SDL3.dll` | SDL 3.4.18 | zlib | `licenses/SDL3.txt` |
| `libshaderc_shared.dll` | shaderc 2026.4 with glslang 16.6.0 and SPIRV-Tools 1.4.363 | Apache 2.0; glslang: BSD, MIT, Apache 2.0 and others | `licenses/Apache-2.0.txt`, `licenses/glslang.txt`, `licenses/SPIRV-Tools.txt` |
| `libstdc++-6.dll`, `libgcc_s_seh-1.dll` | GCC 16.2.0 runtime | GPL 3.0 with the GCC Runtime Library Exception 3.1 | `licenses/GPL-3.0.txt`, `licenses/GCC-Runtime-Library-Exception.txt` |
| `libwinpthread-1.dll` | winpthreads (MinGW-w64) | MIT and BSD | `licenses/winpthreads.txt` |
| `amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_upscaler_vk.dll` | AMD FidelityFX SDK 2.4.0 runtime, unchanged and signed by AMD | AMD's license, binary form only | `licenses/AMD-FidelityFX-SDK.md` |

This software uses libraries from the FFmpeg project under the LGPLv2.1. FFmpeg and libiconv are separate DLLs: you can
replace them with your own builds of the same versions. FFmpeg was built from the unchanged 9.0.2 source, without GPL or
nonfree parts, with this configure line:

```
@FFMPEG_CONFIGURE@
```

## Tools that Prepare runs (tools/)

These are separate programs. Prepare starts them on the player's PC to build the game code there.

| Folder | Component | License | Text |
|---|---|---|---|
| `tools/llvm/` | LLVM-MinGW 20261215 (part of it: clang, LLD, libc++, compiler-rt, libunwind) | Apache 2.0 with LLVM Exceptions | `tools/llvm/LICENSE.TXT` |
| `tools/llvm/` | MinGW-w64 headers and runtime | permissive licenses | `licenses/MinGW-w64-runtime.txt`, `licenses/winpthreads.txt` |
| `tools/python/` | Python 3.12.10 with OpenSSL, libffi and others | PSF License and the licenses listed in it | `tools/python/LICENSE.txt` |
| `tools/python/unicorn/` | **Unicorn 2.1.4** (contains parts of QEMU) | **GPL 2.0**; some parts LGPL 2.0 | `licenses/Unicorn-GPL-2.0.txt`, `licenses/Unicorn-LGPL-2.0.txt`, `licenses/Unicorn-glib.txt` |
| `tools/python/capstone/` | Capstone 5.0.6 | BSD 3-clause | `tools/python/capstone-5.0.6.dist-info/LICENSE.TXT` |
| `tools/python/lz4/` | lz4 for Python 4.4.5 | BSD 3-clause | `tools/python/lz4-4.4.5.dist-info/licenses/LICENSE` |

## Fonts

| Files | License | Text |
|---|---|---|
| Science Gothic, Exo 2, Baloo 2 | SIL Open Font License 1.1 | `ScienceGothic-OFL.txt`, `Exo2-OFL.txt`, `Baloo2-OFL.txt` |
| DejaVu Sans | Bitstream Vera / DejaVu license | `DejaVu-LICENSE.txt` |

## Launcher art

The pictures in `launcher-art/` are MP4ReCOMP's launcher art. They are listed separately from the MIT-licensed code
(`release-manifest.json`), and they are not needed to play.

*Metroid* and *Metroid Prime 4: Beyond* are trademarks of Nintendo. MP4ReCOMP is not affiliated with or endorsed by
Nintendo or Retro Studios.
