MP4ReCOMP for Windows
=====================

MP4ReCOMP turns your own copy of Metroid Prime 4: Beyond (Nintendo Switch) into a native Windows program. It is a
fan project in development. It is not affiliated with or endorsed by Nintendo or Retro Studios.

This is an ALPHA (MP4-0.3.0-alpha). Expect rough edges, and keep copies of your saves (the save folder next to
mp4recomp.exe).

NO GAME FILES OR KEYS INCLUDED. This download has no game data, no game code, no Nintendo fonts and no keys, and it
doesn't get them for you. You need your own copy of the game.

  INSTALL.txt             how to set it up, update it, repair it, go back a version and remove it
  KNOWN-LIMITATIONS.txt   what doesn't work well yet, and what nobody has tested
  CHANGELOG.txt           what is in this version


What your PC needs
------------------
  - Windows 10 or 11, 64-bit
  - a processor with AVX2
  - a graphics card with Vulkan 1.3 and an up-to-date driver
  - about 40 GB free where you put this folder (your game folder stays where it is and is never changed)
  - the Switch 1 version of Metroid Prime 4: Beyond with update 1.1.0 (not the Switch 2 Edition)
Nothing else has to be installed: the compiler and Python that Prepare uses are in this folder. Only AMD FSR 3.1 needs
one more thing, which most PCs already have: Microsoft's Visual C++ Redistributable (x64),
https://aka.ms/vs/17/release/vc_redist.x64.exe


Quick start
-----------
  1. Extract the whole ZIP into a new folder you can write to (not Program Files).
  2. Start mp4recomp.exe. It isn't signed yet, so Windows may ask before it runs.
  3. Choose your game folder and press Prepare. It copies the game data and builds the game code on your PC. This takes
     a while and is done once. INSTALL.txt lists the game files it accepts.
  4. Press Play. In the game, F1 opens the settings (or Guide / Home, or Back + Start on a controller).

First-visit note: The first time you enter an area or see a cutscene, you may notice brief black flashes, missing objects
or stutters while shaders compile. These usually decrease on repeat visits. If flashes keep happening in the same scene,
use Diagnostics in the launcher to export a report, and open an issue at
https://github.com/ShyGuy77/SpaceGirlPrime4/issues

Prepare works offline; only the optional DLAA module below is downloaded, if you ask for it. Nothing about you or your
game is sent anywhere.


Optional: DLAA (RTX graphics cards)
-----------------------------------
MP4ReCOMP contains no NVIDIA software. If you want DLAA, there are two ways to add it:
  - the first time: switch on "DLAA" before you press Prepare. The module is added when Prepare
    has finished; then press Restart once.
  - any time later, without preparing the game again: Settings > Video > "Set up..." in the start screen.
Both ask you to accept NVIDIA's RTX SDKs License and to confirm that you are of legal age. Only then does your PC
download NVIDIA's DLSS SDK files from NVIDIA's GitHub (about 63 MB) and build a small module from them. If that fails,
for example without internet, the game still plays and you can try again later. The module is for your own use on this
PC: please don't pass on nvngx_dlss.dll or mp4_ngx_bridge.dll with copies of MP4ReCOMP.

Without it the game works the same, with Native, AMD FSR 2 and AMD FSR 3.1. To remove it, delete mp4_ngx_bridge.dll,
nvngx_dlss.dll, LICENSE-NVIDIA-RTX-SDKs.txt and prepare\status\dlaa-acceptance.json here, and the folder
%LOCALAPPDATA%\MP4ReCOMP\dlss-sdk.

MP4ReCOMP is not affiliated with or endorsed by NVIDIA. NVIDIA and DLSS are trademarks of NVIDIA Corporation.


Licenses
--------
LICENSE.txt is MP4ReCOMP's own (MIT). THIRD_PARTY_NOTICES.md lists everything else in this folder, with the full texts
in licenses\. SOURCES.md says where the source code of the GPL and LGPL parts is.
