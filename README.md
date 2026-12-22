<div align="center">

<img src="docs/icon/icon_1024.png" alt="MP4ReCOMP" width="128">

# MP4ReCOMP

**A native Windows port of *Metroid Prime 4: Beyond*, built by static recompilation.**

<img src="docs/screenshots/start-screen.png" alt="The MP4ReCOMP start screen, ready to play" width="840">

</div>

---

MP4ReCOMP turns the game's Nintendo Switch code into a native Windows program. The ARM64 code is translated ahead of
time into C and compiled for x86-64 on your PC, and the Switch's operating system and GPU (NVN) are reimplemented on
top of Vulkan. No emulator runs while you play.

It is built on **ZA Recomp** (the *Pokémon Legends: Z-A* port), which is built on **[LAS Recomp](https://github.com/peiikai/LASRecomp)**
by Peiikai, the static recompiler made for *The Legend of Zelda: Link's Awakening*. MP4ReCOMP is also the proof of
concept for a more general Switch recompilation tool.

> [!IMPORTANT]
> **You need your own copy of the game.** MP4ReCOMP does not include any game files, code, assets or fonts.

> [!NOTE]
> This is an alpha (MP4-0.3.0-alpha). Expect rough edges and keep copies of your saves. The first time you visit an area
> there can be short black flashes, missing objects and stutters while shaders compile. It gets much better on repeat
> visits.

## Contents

- [Features](#features)
- [What has been tested](#what-has-been-tested)
- [Requirements](#requirements)
- [Installation](#installation)
- [Optional: DLAA](#optional-dlaa)
- [Troubleshooting](#troubleshooting)
- [Building from source](#building-from-source)
- [Credits](#credits)
- [Legal](#legal)

## Features

- 60 fps at the game's normal speed
- Optional anti-aliasing at full resolution: AMD FSR 2, AMD FSR 3.1, and DLAA on RTX graphics cards. It smooths the
  picture and doesn't raise the frame rate. Native is the default. (The NVIDIA and AMD runtime libraries are not part of
  this repository.)
- A start screen (launcher) that prepares the game from your own files on your PC, once, with everything it needs in the
  download
- Repair, local updates and a way back to the previous version
- Controllers through SDL 3, keyboard and mouse

| Prepare, once | Settings |
|---|---|
| <img src="docs/screenshots/prepare.png" alt="Preparing the game: compiling its code for this PC" width="420"> | <img src="docs/screenshots/settings-video.png" alt="Video settings" width="420"> |

## What has been tested

Two Windows PCs: a desktop with a GeForce RTX 4090 and a laptop with a GeForce RTX 4070. AMD and Intel graphics, NVIDIA
cards without RTX, PCs with 16 GB of memory or less, Linux and Steam Deck are untested, and so is the whole game from
start to end.

What doesn't work well yet, and what is untested: [KNOWN-LIMITATIONS.txt](tools/release/KNOWN-LIMITATIONS.txt).
What changed: [CHANGELOG.txt](tools/release/CHANGELOG.txt).
Found a bug? See [CONTRIBUTING.md](CONTRIBUTING.md).

## Requirements

| | |
|---|---|
| **OS** | Windows 10 or 11, 64-bit |
| **CPU** | x86-64 with AVX2 |
| **GPU** | Vulkan 1.3 with an up-to-date driver |
| **Disk** | About 40 GB free for the MP4ReCOMP folder |
| **Game** | *Metroid Prime 4: Beyond* for Switch 1 with the **1.1.0** update (not the Switch 2 Edition) |

## Installation

Download `MP4ReCOMP-win-x64.zip` from the [releases page](https://github.com/ShyGuy77/SpaceGirlPrime4/releases). You don't
need the `-sources` ZIP to play. The program isn't signed yet, so Windows may warn you when you start it. The release page
lists the SHA-256 of both ZIPs, so you can check your download.

The release ZIP brings its own compiler and Python. The full guide is
[INSTALL.txt](tools/release/INSTALL.txt), which is also in the ZIP. In short:

1. Have your own copy of the game ready in one folder: your `.xci` / `.nsp` base game and 1.1.0 update with your own
   `prod.keys`, or the same files already decrypted, or an extracted `exefs\` and `romfs.bin` with the update applied.
   MP4ReCOMP contains no game files and no keys. It reads yours in memory and doesn't copy them.
2. Extract the whole ZIP into a new folder you can write to and start `mp4recomp.exe`.
3. Choose the game folder and press **Prepare**. It copies the game data and compiles the game code for your PC. This
   takes a while and happens once. Your own files are never changed.
4. Press **Play**.

## Optional: DLAA

MP4ReCOMP contains no NVIDIA software. With an RTX graphics card you can add DLAA from the start screen: switch
it on before you press Prepare, or later under Settings > Video > **Optional: DLAA**. After you accept the
NVIDIA RTX SDKs License and confirm that you are of legal age, your PC downloads NVIDIA's DLSS SDK files from NVIDIA's
GitHub (about 63 MB, or a ZIP you downloaded yourself) and builds a small module from them for your own use. The game works the same without it.

MP4ReCOMP is not affiliated with or endorsed by NVIDIA. NVIDIA and DLSS are trademarks of NVIDIA Corporation.

## Troubleshooting

- **Logs**: open **Diagnostics** at the top right of the start screen; `mp4recomp.log` next to the program is the latest
  one. The profile folder of your Windows user is written as `<USER>` in the logs, so they can be shared.
- **Prepare stops**: the start screen names the reason; `prepare\status\prepare.log` lists what was found and run.
- **Repair, update, roll back**: see [INSTALL.txt](tools/release/INSTALL.txt).

## Building from source

MP4ReCOMP builds on Windows with MSYS2 (UCRT64: clang, SDL 3, FFmpeg, shaderc, Vulkan headers) and Python 3. The
inherited setup notes are in [docs/BUILD-windows.md](docs/BUILD-windows.md). In an MSYS2 UCRT64 shell:

    make deps-windows
    make -j8 B=build/mp4-id1 RELEASE=1 DEPS=build/deps-win build/mp4-id1/mp4recomp.exe

The release package is made by `tools/mp4inspect/mp4_make_release.py` from the files that
`tools/release/release-allowlist.txt` names. It also needs files that are not in this repository: the launcher's pictures,
the AMD FidelityFX DLLs, and the downloads listed in `tools/release/downloads.json`.

Where things are: the recompiler is in `tools/`, the runtime in `runtime/` (HLE services, the NVN implementation in
`runtime/nvn/`, the Vulkan backend in `runtime/nvn/vulkan/` and the Maxwell shader translator in
`runtime/nvn/maxwell/`), and the *Metroid Prime 4* tools in `tools/mp4inspect/`.

Never commit or attach Nintendo files (game files, extracted data, generated code, fonts, saves).

## Credits

- **[Peiikai](https://github.com/peiikai)**: creator of [LAS Recomp](https://github.com/peiikai/LASRecomp), the static
  recompiler, runtime, renderers and shader translator this port is built on.
- **[Hexveil404](https://github.com/Hexveil404)**: the Pokémon Legends: Z-A port (ZA Recomp) this port started from.
- **ZA Recomp contributors**: [@Primus92](https://github.com/Primus92), [@Atterax](https://github.com/Atterax),
  [@wimw85](https://github.com/wimw85), [@lucabravi](https://github.com/lucabravi) and everyone who reported issues
  and tested builds.
- **LAS Recomp contributors**: see [docs/LASRecomp-README.md](docs/LASRecomp-README.md#credits).
- **[Ryujinx](https://github.com/Ryujinx/Ryujinx)**, used as a behavioural reference,
  **[envytools](https://github.com/envytools/envytools)** and **[Switchbrew](https://switchbrew.org)** for GPU and
  system documentation.
- **Everyone who wrote commits**: see [CONTRIBUTORS.md](CONTRIBUTORS.md).
- **[metroid-prime-4-recomp](docs/MP4ReCOMP_PERF2_Timing_Provenance.md)** by Jeff Aigner, for the design of the frame timing.
- **Libraries**: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Legal

MP4ReCOMP is a fan project. It is not affiliated with, endorsed or sponsored by Nintendo or Retro Studios.
*Metroid* and *Metroid Prime 4: Beyond* are trademarks of Nintendo. No game files, code, assets or fonts are included;
you must provide your own legally obtained copy of the game.

The code is released under the [MIT License](LICENSE) (LAS Recomp © Peiikai; MP4ReCOMP's additions © MP4ReCOMP
Contributors). Third-party components keep their own licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
