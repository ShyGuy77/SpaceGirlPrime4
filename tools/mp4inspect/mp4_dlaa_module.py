#!/usr/bin/env python3
"""REL-01C: the optional NVIDIA DLAA module, made on the player's own PC. MP4ReCOMP ships nothing of NVIDIA's.

Only when the player accepted the NVIDIA RTX SDKs licence in the launcher (the receipt below), this:
  1 DLAA_DOWNLOADING  gets the pinned files of NVIDIA's DLSS SDK from NVIDIA's own GitHub (~63 MB), or takes them from
                      a ZIP of that repository the player downloaded (--zip)
  2 DLAA_CHECKING     every file must have the SHA-256 pinned here
  3 DLAA_BUILDING     compiles mp4_ngx_bridge.dll (runtime/nvn/ngx) with the program's own compiler
  4 DLAA_INSTALLING   puts mp4_ngx_bridge.dll, nvngx_dlss.dll and NVIDIA's licence next to mp4recomp.exe
  5 READY

The SDK files are kept in %LOCALAPPDATA%\\MP4ReCOMP\\dlss-sdk (outside the installation). The status file has the same
four lines as Prepare's. Prepare never runs this and never looks at its result: a stop here (offline, not accepted, a
wrong file) only means the game runs without DLAA.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import urllib.request
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mp4_launcher_pipeline as _pipeline
from mp4_launcher_pipeline import PipelineError, status_write
from mp4_bundle import BundleError, sha_file, verify as verify_bundle
from mp4_host import HOST_MODULE
from mp4_native_abi import AbiError, pe_metadata
from mp4_prepare import Layout, redact_user
import mp4_standalone

STAGES = ('DLAA_DOWNLOADING', 'DLAA_CHECKING', 'DLAA_BUILDING', 'DLAA_INSTALLING', 'READY', 'BLOCKED')
_pipeline.STAGES = set(_pipeline.STAGES) | set(STAGES)  # (the shared writer validates against this set)

LICENSE_NAME = 'NVIDIA RTX SDKs LICENSE'
COMMIT = '9981c6350dc58c0ce21f024fd65e31e851c31689'  # NVIDIA/DLSS, SDK 310.9.16
BASE_URL = 'https://raw.githubusercontent.com/NVIDIA/DLSS/' + COMMIT + '/'
ZIP_URL = 'https://github.com/NVIDIA/DLSS/archive/' + COMMIT + '.zip'
# path in NVIDIA's repository: (SHA-256, bytes)
SDK_LIB = 'lib/Windows_x86_64/x64/nvsdk_ngx_s.lib'
SDK_DLL = 'lib/Windows_x86_64/rel/nvngx_dlss.dll'
SDK_LICENSE = 'LICENSE.txt'
PINS = {
    SDK_LICENSE: ('d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0', 26620),
    'include/nvsdk_ngx.h': ('dc38e7467cf415379c9d12ae1b6e4a494c453ed92720fb53e92aecb523e7b848', 40289),
    'include/nvsdk_ngx_defs.h': ('ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e', 44313),
    'include/nvsdk_ngx_params.h': ('943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc', 7744),
    'include/nvsdk_ngx_helpers.h': ('5bcbadfe7478b802cf6d3aca4dc5ddd7d0889b99726e69c63f9e9bd555f44471', 5317),
    'include/nvsdk_ngx_vk.h': ('2d364ce7132881eb669e9498fd570d74cba563b1fbebc82c235f8e1ad2dd8b6d', 38382),
    'include/nvsdk_ngx_defs_vk.h': ('0a24d0861ace7d6b9362a67b7f08bea1b33ea123c5ce730b19133de8a891d031', 3196),
    'include/nvsdk_ngx_helpers_vk.h': ('c192bff72138f12f770db48e12c1d8f712dfc81ea0e8e055ebb27d8dd1b31623', 19720),
    SDK_LIB: ('7b9a5239c1145af5f645ab472aa066f9ea79db36ac819562312aae69d65f3765', 3782490),
    SDK_DLL: ('d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e', 58956912),
}

BRIDGE = 'mp4_ngx_bridge.dll'
LICENSE_DEST = 'LICENSE-NVIDIA-RTX-SDKs.txt'
EXPORTS = {'mp4ngx_abi', 'mp4ngx_set_log', 'mp4ngx_status', 'mp4ngx_available', 'mp4ngx_instance_extensions',
           'mp4ngx_device_extensions', 'mp4ngx_init', 'mp4ngx_shutdown', 'mp4ngx_evaluate'}
SYSTEM_IMPORTS = {'advapi32.dll', 'kernel32.dll', 'user32.dll', 'version.dll'}  # (+ api-ms-win-crt-*: the Windows CRT)
CXX = 'x86_64-w64-mingw32-clang++.exe'


def check_acceptance(receipt):
    """The launcher writes this file when the player presses Accept; nothing is downloaded without it."""
    try:
        r = json.loads(Path(receipt).read_text(encoding='utf-8'))
    except (OSError, ValueError):
        raise PipelineError('DLAA_NOT_ACCEPTED') from None
    if (not isinstance(r, dict) or r.get('accepted') is not True or r.get('license') != LICENSE_NAME
            or r.get('sdk_commit') != COMMIT):
        raise PipelineError('DLAA_NOT_ACCEPTED')


def cache_dir():
    base = os.environ.get('LOCALAPPDATA')
    if not base or not Path(base).is_absolute():
        raise PipelineError('INTERNAL_IO_ERROR')
    return Path(base) / 'MP4ReCOMP' / 'dlss-sdk' / COMMIT


def pinned(path, rel):
    want, size = PINS[rel]
    return path.is_file() and not path.is_symlink() and path.stat().st_size == size and sha_file(path) == want


def copy_exactly(src, dest, rel, progress):
    """A stream of the pinned size and hash into dest (through a .part file), else False."""
    want, size = PINS[rel]
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_name(dest.name + '.part')
    done = 0
    with part.open('wb') as out:
        while block := src.read(min(1 << 18, size + 1 - done)):
            out.write(block)
            done += len(block)
            if done > size:
                break
            progress(done)
    if done != size or sha_file(part) != want:
        part.unlink()
        return False
    os.replace(part, dest)
    return True


def fetch(cache, status, opener=None, attempts=3, wait=2.0):
    """The pinned files from NVIDIA's GitHub into the cache; files already there are kept."""
    opener = opener or urllib.request.build_opener()
    total = sum(size for _, size in PINS.values()) >> 10
    before = 0
    for rel, (_, size) in PINS.items():
        dest = cache / rel
        status('DLAA_DOWNLOADING', done=min(before >> 10, total), total=total)
        last = [time.monotonic()]

        def progress(done):
            if time.monotonic() - last[0] >= 0.5:
                last[0] = time.monotonic()
                status('DLAA_DOWNLOADING', done=min((before + done) >> 10, total), total=total)

        if not pinned(dest, rel):
            for n in range(attempts):
                category = 'DLAA_DOWNLOAD_FAILED'
                try:
                    with opener.open(BASE_URL + rel, timeout=30) as src:
                        if copy_exactly(src, dest, rel, progress):
                            break
                    category = 'DLAA_DOWNLOAD_MISMATCH'
                except PermissionError:
                    raise
                except OSError as e:  # (urllib's errors and timeouts are OSErrors)
                    if getattr(e, 'errno', None) == 28:
                        raise PipelineError('LOW_SPACE') from None
                except Exception as e:  # http.client's own errors (a connection cut short)
                    if type(e).__module__ != 'http.client':
                        raise
                if n + 1 == attempts:
                    raise PipelineError(category)
                time.sleep(wait)
        before += size
    status('DLAA_DOWNLOADING', done=total, total=total)


def import_zip(archive, cache, status):
    """The same files from a ZIP of NVIDIA's repository at the pinned commit (ZIP_URL)."""
    total = sum(size for _, size in PINS.values()) >> 10
    before = 0
    try:
        with zipfile.ZipFile(archive) as z:
            names = {}
            for info in z.infolist():
                top, _, rel = info.filename.partition('/')  # (GitHub puts everything in DLSS-<commit>/)
                for name in (info.filename, rel):
                    if name in PINS:
                        names.setdefault(name, info)
            if set(names) != set(PINS):
                raise PipelineError('DLAA_ZIP_WRONG_VERSION')
            for rel, (_, size) in PINS.items():
                status('DLAA_DOWNLOADING', done=before >> 10, total=total)
                if not pinned(cache / rel, rel):
                    with z.open(names[rel]) as src:
                        if not copy_exactly(src, cache / rel, rel, lambda done: None):
                            raise PipelineError('DLAA_ZIP_WRONG_VERSION')
                before += size
    except (zipfile.BadZipFile, NotImplementedError, RuntimeError, EOFError):
        raise PipelineError('DLAA_ZIP_UNREADABLE') from None
    except FileNotFoundError:
        raise PipelineError('DLAA_ZIP_UNREADABLE') from None


def run_tool(cmd, cwd, log):
    with log.open('ab') as out:
        try:
            r = subprocess.run([str(c) for c in cmd], cwd=cwd, stdin=subprocess.DEVNULL, stdout=out, stderr=out,
                               timeout=600, creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        except (OSError, subprocess.TimeoutExpired):
            raise PipelineError('DLAA_BUILD_FAILED') from None
    if r.returncode:
        raise PipelineError('DLAA_BUILD_FAILED')


def check_bridge(dll):
    try:
        exports, imports = pe_metadata(dll.read_bytes())
    except (OSError, AbiError, ValueError):
        raise PipelineError('DLAA_BUILD_UNEXPECTED') from None
    other = {i for i in imports if i not in SYSTEM_IMPORTS and not i.startswith('api-ms-win-crt-')}
    if set(exports) != EXPORTS or other:
        raise PipelineError('DLAA_BUILD_UNEXPECTED')


def build(cxx, source, sdk, work, log):
    """mp4_ngx_bridge.dll from the sources in the installation and NVIDIA's static library."""
    if work.exists():
        shutil.rmtree(work)  # (only ever this step's own objects)
    work.mkdir(parents=True)
    ngx = source / 'runtime/nvn/ngx'
    compile_ = [cxx, '-O2', '-std=c++17']
    run_tool([*compile_, '-DMP4_NGX_BRIDGE_DLL', '-DWIN32_LEAN_AND_MEAN', '-I', sdk / 'include',
              '-I', source / 'third_party/vulkan-headers', '-c', ngx / 'mp4_ngx.cpp', '-o', 'mp4_ngx.o'], work, log)
    run_tool([*compile_, '-Wall', '-Wextra', '-Werror', '-c', ngx / 'msvc_rt_shim.cpp', '-o', 'msvc_rt_shim.o'], work, log)
    run_tool([cxx, '-shared', '-static', 'mp4_ngx.o', 'msvc_rt_shim.o', sdk / SDK_LIB, ngx / 'mp4_ngx_bridge.def',
              '-o', BRIDGE, '-ladvapi32', '-luser32', '-lversion', '-lucrt', '-Wl,-s', '-Wl,--no-insert-timestamp',
              *('-Wl,-Xlink=/nodefaultlib:' + lib for lib in ('libcmt', 'oldnames', 'libcpmt'))], work, log)
    check_bridge(work / BRIDGE)
    return work / BRIDGE


def place(src, dest):
    """src as dest; a different file that was there stays as <name>.previous."""
    if dest.is_file() and sha_file(dest) == sha_file(src):
        return
    new = dest.with_name(dest.name + '.new')
    try:
        shutil.copyfile(src, new)
        if dest.exists():
            os.replace(dest, dest.with_name(dest.name + '.previous'))
        os.replace(new, dest)
    except PermissionError:
        raise PipelineError('DLAA_FILES_IN_USE') from None


def run(layout, receipt, archive, cache, status, note, opener=None):
    check_acceptance(receipt)
    note('The NVIDIA RTX SDKs licence was accepted in the launcher')
    status('DLAA_CHECKING')
    if layout.install is None or not (layout.install / HOST_MODULE).is_file():
        raise PipelineError('WORKSPACE_NOT_READY')
    try:
        verify_bundle(layout.source, full=True)
    except BundleError as e:
        raise PipelineError(str(e)) from None
    opener = opener or urllib.request.build_opener()  # (reads the proxy settings: toolchain() clears the environment)
    cc = mp4_standalone.toolchain(layout)
    cxx = mp4_standalone.regular_path(cc.with_name(CXX), 'TOOLS_DAMAGED')
    inventory = json.loads((layout.install / 'tool-files.json').read_text(encoding='utf-8'))
    if sha_file(cxx) != inventory.get(cxx.relative_to(layout.install).as_posix()):
        raise PipelineError('TOOLS_DAMAGED')
    if archive:
        note('Taking the SDK files from a ZIP the player chose')
        import_zip(archive, cache, status)
    else:
        note('Getting the SDK files from ' + BASE_URL)
        fetch(cache, status, opener)
    status('DLAA_CHECKING')
    if not all(pinned(cache / rel, rel) for rel in PINS):
        raise PipelineError('DLAA_DOWNLOAD_MISMATCH')
    note('SDK files checked')
    status('DLAA_BUILDING')
    dll = build(cxx, layout.source, cache, layout.stage_dir / 'dlaa-build', layout.stage_dir / 'dlaa-build.log')
    note('Built ' + BRIDGE + ' ' + sha_file(dll))
    status('DLAA_INSTALLING')
    # (the bridge last: the game looks for it first, so a half-placed module is never picked up)
    for src, name in ((cache / SDK_LICENSE, LICENSE_DEST), (cache / SDK_DLL, 'nvngx_dlss.dll'), (dll, BRIDGE)):
        place(src, layout.install / name)
    note('The DLAA module is in place')
    status('READY')
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--install', type=Path, required=True)
    ap.add_argument('--status', type=Path, required=True)
    ap.add_argument('--receipt', type=Path, required=True, help='what the launcher wrote when the licence was accepted')
    ap.add_argument('--zip', type=Path, help="a ZIP of NVIDIA's DLSS repository at the pinned commit")
    ap.add_argument('--cache', type=Path, help='where the SDK files are kept (default: %%LOCALAPPDATA%%)')
    a = ap.parse_args(argv)
    log = a.status.parent / 'dlaa.log'

    def note(msg):
        try:
            with log.open('a', encoding='utf-8') as f:
                f.write(time.strftime('%Y-%m-%d %H:%M:%S') + '  ' + redact_user(msg) + '\n')
        except OSError:
            pass

    def status(stage, detail='', done=0, total=0):
        try:
            status_write(a.status, stage, detail, units_done=done, units_total=total)
        except PermissionError:  # (as Prepare: a progress update can be skipped, a result not)
            if stage in ('READY', 'BLOCKED'):
                raise

    try:
        a.status.parent.mkdir(parents=True, exist_ok=True)
        layout = Layout(install=a.install.resolve(strict=True))
        return run(layout, a.receipt, a.zip, a.cache or cache_dir(), status, note)
    except Exception as e:
        category = (str(e) if isinstance(e, PipelineError) else
                    'INTERNAL_IO_ERROR' if isinstance(e, (OSError, ValueError)) else 'PREPARE_HELPER_FAILED')
        note('STOPPED: ' + category + ('' if isinstance(e, PipelineError) else ' (' + repr(e)[:200] + ')'))
        try:
            status('BLOCKED', category)
        except (OSError, PipelineError):
            pass
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
