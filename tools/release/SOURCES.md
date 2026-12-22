# Source code

The GPL and LGPL parts of this download come with their source code. For the first three it is in the companion ZIP,
published next to this one:

**`@SOURCES_ZIP@`**

| Part | Used for | Source in the companion ZIP | SHA-256 | From |
|---|---|---|---|---|
@SOURCES_TABLE@

FFmpeg's source is unchanged. It was built by MP4ReCOMP's `tools/build_deps_windows.sh` with MSYS2's UCRT64 clang and this
configure line:

```
@FFMPEG_CONFIGURE@
```

libiconv's DLL is MSYS2's own build. Its source package holds the original archive, MSYS2's patches and the build recipe
(PKGBUILD). Unicorn's DLL is the one in the official Python package; its source archive is the one its authors
published with it, with the build scripts (`setup.py`, `src/CMakeLists.txt`).

## GCC runtime (libstdc++-6.dll, libgcc_s_seh-1.dll)

GPL 3.0 with the GCC Runtime Library Exception, MSYS2's own unchanged build. The complete source package, with the
patches and the build recipe, is on MSYS2's server:

https://repo.msys2.org/mingw/sources/mingw-w64-gcc-16.2.0-6.src.tar.zst

If that link stops working, ask the MP4ReCOMP project for a copy.

## MP4ReCOMP

`prepare/src/` holds the source of the parts that run on your PC during Prepare. The other parts listed in
`THIRD_PARTY_NOTICES.md` have licenses that don't ask for source code.
