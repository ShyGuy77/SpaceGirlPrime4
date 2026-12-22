#!/bin/bash
# make deps-windows (MSYS2 UCRT64 shell): what the shipped Windows build links against instead of MSYS2's packages,
# built from pinned sources into build/deps-win. MSYS2's FFmpeg is a GPLv3 build (x264, x265, xvid, ...); the
# release uses an LGPL v2.1+ FFmpeg that can only decode what movie.c plays: Metroid Prime 4's movies are H.264
# video + AAC audio in MP4; VP8 / VP9 / Vorbis in WebM stay for movie.c's other path (not Opus: FFmpeg's decoder needs
# swresample, one more DLL, and no movie uses it). Plus swscale. No encoders, muxers, filters, devices, network,
# hardware decoding or external libraries.
# SDL3 (zlib licence) and the compiler runtime DLLs still come from MSYS2.
# Needs: the packages from tools/setup_windows.ps1 (clang, make, nasm). Skipped when its output exists
# (delete build/deps-win to redo).
set -euo pipefail
cd "$(dirname "$0")/.."
P=$PWD/build/deps-win
S=$P/src
mkdir -p "$S"
JOBS=$(nproc)

fetch() {  # url sha256 file
    [ -f "$S/$3" ] || curl -fsSL -o "$S/$3.part" "$1" && { [ -f "$S/$3" ] || mv "$S/$3.part" "$S/$3"; }
    echo "$2  $S/$3" | sha256sum -c --quiet
}
unpack() { rm -rf "$S/$2" && mkdir -p "$S/$2" && tar -xf "$S/$1" -C "$S/$2" --strip-components 1; }

fetch https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz \
      8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e ffmpeg-9.0.2.tar.xz

if [ ! -f "$P/lib/libavcodec.dll.a" ]; then
    unpack ffmpeg-9.0.2.tar.xz ffmpeg
    # --prefix is a neutral name, not this folder: configure's arguments end up in the DLLs (avcodec_configuration()), and
    # its install rules don't take a path with spaces. --disable-autodetect also turns threads off: Windows' own are
    # asked for by name (movie.c decodes with 4 threads). The two clock functions avutil takes from winpthread are
    # linked in, so these DLLs need only each other and Windows.
    rm -rf "$S/stage"
    (cd "$S/ffmpeg" && ./configure --prefix=/deps-win --cc=clang --cxx=clang++ --arch=x86_64 --target-os=mingw32 \
        --disable-gpl --disable-version3 --disable-nonfree \
        --enable-shared --disable-static --disable-debug \
        --disable-autodetect --disable-pthreads --enable-w32threads \
        --disable-programs --disable-doc --disable-network --disable-avdevice --disable-avfilter --disable-swresample \
        --disable-everything --disable-hwaccels --disable-encoders --disable-muxers \
        --enable-protocol=file --enable-demuxer=mov,matroska \
        --enable-decoder=h264,aac,vp8,vp9,vorbis --enable-parser=h264,aac,vp8,vp9,vorbis \
        --extra-ldflags=-static-libgcc --extra-libs='-Wl,-Bstatic -lwinpthread -Wl,-Bdynamic' \
        && make -j"$JOBS" && make install DESTDIR=../stage)
    grep -qx '#define FFMPEG_LICENSE "LGPL version 2.1 or later"' "$S/ffmpeg/config.h" ||
        { echo "deps-win: FFmpeg is not LGPL v2.1+"; exit 1; }
    for c in H264_DECODER AAC_DECODER VP8_DECODER VP9_DECODER VORBIS_DECODER MOV_DEMUXER MATROSKA_DEMUXER; do
        grep -qx "#define CONFIG_$c 1" "$S/ffmpeg/config_components.h" ||  # (configure only warns when it drops one)
            { echo "deps-win: FFmpeg was configured without $c"; exit 1; }
    done
    cp -r "$S/stage/deps-win/." "$P/"
fi
(cd "$P/bin" && echo "deps-win:" *.dll)
