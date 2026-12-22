#!/usr/bin/env python3
"""REL-01C: the Windows release package, made only from files that tools/release/release-allowlist.txt names.

    python -B tools/mp4inspect/mp4_make_release.py --build build/mp4-id1 --ffmpeg build/deps-win/bin --dlls <folder>
           --art <launcher-art folder> --downloads <folder> --sources <folder> --out <folder> [--name MP4ReCOMP-win-x64] [--write-allowlist]

  --build      mp4recomp.exe and mp4recomp.dll.a (make RELEASE=1 DEPS=build/deps-win)
  --ffmpeg     the LGPL FFmpeg DLLs (make deps-windows)
  --dlls       SDL3, shaderc, GCC runtime, winpthreads, libiconv and AMD's two FSR 3.1 DLLs
  --art        the launcher's pictures (ART_FILES; not in the repository)
  --downloads  Python, the three wheels and LLVM-MinGW (tools/release/downloads.json: tools)
  --sources    the source archives of the GPL and LGPL parts (downloads.json: sources)

The package's files are collected by fixed lists (collect()); nothing is found by looking into folders. Then every file
must be in the allowlist with the same SHA-256 and license, and every line of the allowlist must be in the package. A
change is made on purpose with --write-allowlist and reviewed as a diff. LLVM-MinGW has its own allowlist
(mp4_trim_llvm.py). Before anything is written the privacy scan must pass (scan()), and no file may be NVIDIA's.

Makes <name>.zip (with release-manifest.json, SHA256SUMS, licenses/, notices, README) and <name>-sources.zip. The same
inputs always give the same bytes. This only writes local files: publishing is somebody else's decision.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import re
import sys
import zipfile

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
import mp4_bundle
import mp4_dlaa_module
import mp4_trim_llvm
from mp4_host import BUILD_REL, HOST_MODULE, IMPLIB_NAME
from mp4_native_abi import AbiError, pe_metadata
from mp4_trim_llvm import safe_rel

REPO = SCRIPT_DIR.parents[1]
IDENTITY = '752a55f3b820c47b-8275FBE1EC5191C2'
IMPLIB_SHA256 = '06122e6eaa9cfddecd18fa467a6cdc6cfb6a82ad8d80444e394358be6ec08372'

# The Makefile's GAMELIB_SRCS and GENFLAGS (its two spaces at the end count): together they must give IDENTITY
GAMELIB_SRCS = """tools/mp4inspect/build_registry.json tools/game_addresses.py runtime/game_addresses/versions.h
runtime/game_addresses/patches_v1_0_0.h runtime/game_addresses/patches_v1_0_1.h tools/gen.py tools/lifter.py
tools/analyze.py tools/nso.py tools/passes.py tools/simd_c.py tools/flagfuse.py tools/regpromote.py
tools/gamelib_entry.c runtime/hle/hle_symbols.txt tools/mp4_timing_patches.py runtime/cpu.h runtime/simd.h
runtime/simd_fp.h runtime/gamelib.h""".split()
GENFLAGS = ('-O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden -Iruntime '
            '-D_FILE_OFFSET_BITS=64 -march=x86-64-v3  ')
PREPARE_SCRIPTS = """mp4_prepare mp4_bundle mp4_full_lift mp4_host mp4_init_start mp4_standalone mp4_container
mp4_launcher_pipeline mp4_lift_probe mp4_native_abi mp4_native_compile mp4_native_opt mp4_preflight
mp4_runtime_probe mp4_startup_failure nso_report mp4_dlaa_module mp4_update""".split()
BRIDGE_SRCS = """runtime/nvn/mp4_ngx.h runtime/nvn/ngx/mp4_ngx.cpp runtime/nvn/ngx/retention.h
runtime/nvn/ngx/msvc_rt_shim.cpp runtime/nvn/ngx/mp4_ngx_bridge.def""".split()
VULKAN_HEADERS = ['third_party/vulkan-headers/' + n for n in """vulkan/vk_platform.h vulkan/vulkan.h vulkan/vulkan_core.h
vk_video/vulkan_video_codec_av1std.h vk_video/vulkan_video_codec_av1std_decode.h
vk_video/vulkan_video_codec_av1std_encode.h vk_video/vulkan_video_codec_h264std.h
vk_video/vulkan_video_codec_h264std_decode.h vk_video/vulkan_video_codec_h264std_encode.h
vk_video/vulkan_video_codec_h265std.h vk_video/vulkan_video_codec_h265std_decode.h
vk_video/vulkan_video_codec_h265std_encode.h vk_video/vulkan_video_codec_vp9std.h
vk_video/vulkan_video_codec_vp9std_decode.h vk_video/vulkan_video_codecs_common.h""".split()]

FFMPEG_DLLS = ('avcodec-63.dll', 'avformat-63.dll', 'avutil-61.dll', 'swscale-10.dll')
OTHER_DLLS = {'SDL3.dll': 'Zlib', 'libshaderc_shared.dll': 'Apache-2.0', 'libstdc++-6.dll': 'GPL-3.0-with-GCC-exception',
              'libgcc_s_seh-1.dll': 'GPL-3.0-with-GCC-exception', 'libwinpthread-1.dll': 'MIT', 'libiconv-2.dll': 'LGPL-2.1',
              'amd_fidelityfx_loader_vk.dll': 'AMD-FidelityFX-SDK', 'amd_fidelityfx_upscaler_vk.dll': 'AMD-FidelityFX-SDK'}
# Run 206: without these the launcher falls back to outlines and system fonts. (launcher.mm / menu.mm look for the art
# in <program>/launcher-art/ and the fonts next to the program: rt_resource.) Every file is required.
ART_FILES = ('hero.jpg', 'space.jpg', 'icons/helmet-transparent.png', 'icons/helmet-256.png', 'icons/helmet-128.png',
             'animation/morphball-prototype-disc.png', 'animation/morphball-prototype-crop.png')
FONT_FILES = (  # (source path, name next to the program) - as  shipped them
    ('third_party/fonts/ScienceGothic/ScienceGothic-Medium.ttf', 'ScienceGothic-Medium.ttf'),
    ('third_party/fonts/ScienceGothic/ScienceGothic-Bold.ttf', 'ScienceGothic-Bold.ttf'),
    ('third_party/fonts/ScienceGothic/OFL.txt', 'ScienceGothic-OFL.txt'),
    ('third_party/fonts/Exo2/Exo2-Regular.ttf', 'Exo2-Regular.ttf'),
    ('third_party/fonts/Exo2/Exo2-SemiBold.ttf', 'Exo2-SemiBold.ttf'),
    ('third_party/fonts/Exo2/Exo2-Bold.ttf', 'Exo2-Bold.ttf'),
    ('third_party/fonts/Exo2/OFL.txt', 'Exo2-OFL.txt'),
    ('third_party/fonts/Baloo2/Baloo2-SemiBold.ttf', 'Baloo2-SemiBold.ttf'),
    ('third_party/fonts/Baloo2/OFL.txt', 'Baloo2-OFL.txt'),
    ('third_party/fonts/DejaVu/DejaVuSans.ttf', 'DejaVuSans.ttf'),
    ('third_party/fonts/DejaVu/DejaVuSans-Bold.ttf', 'DejaVuSans-Bold.ttf'),
    ('third_party/fonts/DejaVu/LICENSE', 'DejaVu-LICENSE.txt'),
    ('LICENSE', 'LICENSE.txt'),
    ('THIRD_PARTY_NOTICES.md', 'THIRD_PARTY_NOTICES.md'),
)
ART = tuple('launcher-art/' + rel for rel in ART_FILES)
ART_LICENSE = 'MP4ReCOMP launcher art'
# Windows' own modules that the program and its DLLs may import (+ api-ms-win-*, ext-ms-*); vulkan-1.dll: the driver's
SYSTEM_MODULES = set("""advapi32 bcrypt gdi32 imm32 kernel32 ole32 oleaut32 setupapi shell32 user32 version vulkan-1 winmm
ws2_32 msvcrt ntdll d3dcompiler_47 dxgi d3d12 d3d11 dbghelp shlwapi""".split())
# AMD's DLLs (optional, loaded only for FSR 3.1) use Microsoft's Visual C++ runtime: README.txt says where to get it
VC_RUNTIME = {'vcruntime140.dll', 'vcruntime140_1.dll', 'msvcp140.dll'}

LICENSE_FILES = [  # (in the package's licenses/, where the text is in the repository)
    *((n, 'tools/release/licenses/' + n) for n in """Apache-2.0.txt FFmpeg-LGPL-2.1.txt FFmpeg-LICENSE.md GPL-3.0.txt
GCC-Runtime-Library-Exception.txt MinGW-w64-runtime.txt SDL3.txt SPIRV-Tools.txt Unicorn-GPL-2.0.txt Unicorn-LGPL-2.0.txt
Unicorn-glib.txt Vulkan-Headers.txt VulkanMemoryAllocator.txt AMD-FidelityFX-SDK.md glslang.txt libiconv-LGPL-2.1.txt
stb_image.txt winpthreads.txt""".split()),
    ('imgui.txt', 'third_party/imgui/LICENSE.txt'), ('SMAA.txt', 'third_party/smaa/LICENSE.txt'),
    ('FSR2.txt', 'third_party/fsr2/LICENSE.txt'), ('ffx-api.txt', 'third_party/ffx-api/LICENSE.txt'),
    ('Ryujinx.txt', 'third_party/ryujinx/LICENSE.txt'), ('PrimeRecomp.txt', 'runtime/nvn/ngx/LICENSE-PrimeRecomp.txt'),
    ('frame-timing.txt', 'tools/release/licenses/frame-timing.txt'),
]
NOTICE_SECTIONS = {'FSR1.txt': '## AMD FidelityFX Super Resolution 1', 'XeGTAO.txt': '## XeGTAO'}  # (in the repository's notices)
PTH = b'python312.zip\n.\n../../prepare/src/tools\n../../prepare/src/tools/mp4inspect\n'  # (nothing outside the package)
# parts of the embeddable Python that nothing in the package uses. Keep unicodedata.pyd: without it no host name can be
# looked up (the idna codec), so the optional DLAA module could not be downloaded.
UNUSED_PYTHON = frozenset("""_decimal.pyd _elementtree.pyd _msi.pyd _multiprocessing.pyd _sqlite3.pyd _uuid.pyd _zoneinfo.pyd
pyexpat.pyd python.cat pythonw.exe sqlite3.dll winsound.pyd""".split())
PLAYER_DOCS = ('README.txt', 'INSTALL.txt', 'KNOWN-LIMITATIONS.txt', 'CHANGELOG.txt')  # (tools/release/, with Windows line ends)
# made here from the other files: listed in release-manifest.json, not in the allowlist
GENERATED = ('mp4recomp.exe.gamelib-id.json', 'tool-files.json', 'prepare/manifest.json', 'release-manifest.json', 'SHA256SUMS')

FORBIDDEN_NAMES = re.compile(  # settings, saves, caches, logs, Prepare's work, game files, keys
    r'(^|/)(mp4-game\.txt|larecomp\.ini|romfs\.bin|main\.npdm|prod\.keys|title\.keys|launcher-status\.txt|'
    r'dlaa-[^/]*|[^/]*\.keys\.[^/]*|[^/]*\.(log|ini|sav|keys|xci|nsp|nca|bfttf|dmp|pdb|pending|part|id))$'
    r'|^(save|cache|logs|build|screenshots|textures|mods|exefs)/|^prepare/(work|game|status|build|updates|rollback)/|(^|/)(__pycache__|\.git)/'
    r'|(^|/)(lasgame|mp4game)[^/]*\.dll$', re.I)
IMPORT_TOOLS = re.compile(r'(^|/)(zaimport|mp4exefs|mp4probe|libhac|private-import)[^/]*(/|$)', re.I)  # nothing that decrypts
NVIDIA_NAMES = re.compile(r'(^|/)(lib)?(nvngx|nvsdk|nvidia|mp4_ngx_bridge\.dll|license-nvidia)[^/]*$', re.I)
NVIDIA_HASHES = {digest for digest, _ in mp4_dlaa_module.PINS.values()}


# looked at by hand: an example in one of Python's own help texts, not somebody's folder
KNOWN_PATHS = {('tools/python/python312.dll', 'c:/users/barney')}


class ReleaseError(Exception):
    pass


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read(path):
    path = Path(path)
    if path.is_symlink() or not path.is_file():
        raise ReleaseError('missing or linked: ' + str(path))
    return path.read_bytes()


def text(path):
    """A text file of the repository, always with LF line ends."""
    return read(path).replace(b'\r\n', b'\n')


def load_pins(repo):
    return json.loads(text(repo / 'tools/release/downloads.json'))


def pinned_download(folder, item):
    data = read(Path(folder) / item['url'].rsplit('/', 1)[-1])
    if sha(data) != item['sha256']:
        raise ReleaseError('not the pinned download: ' + item['url'].rsplit('/', 1)[-1])
    return data


def notice_section(notices, heading):
    """The license text (the ``` block) under a heading of the repository's THIRD_PARTY_NOTICES.md."""
    m = re.search(re.escape(heading) + r'\n+```\n(.*?)\n```', notices, re.S)
    if not m:
        raise ReleaseError('no license text under "' + heading + '"')
    return (m.group(1) + '\n').encode()


def fill(template, **values):
    for key, value in values.items():
        template = template.replace(f'@{key}@', value)
    if left := re.search(r'@[A-Z_]+@', template):
        raise ReleaseError('not filled in: ' + left.group())
    return template.encode()


def collect_tools(repo, downloads):
    """{path: (bytes, license)} of tools/"""
    files = {}
    licenses = {'python': 'PSF-2.0', 'capstone': 'BSD-3-Clause', 'unicorn': 'GPL-2.0', 'lz4': 'BSD-3-Clause'}
    for item in load_pins(repo)['tools']:
        name = item['url'].rsplit('/', 1)[-1]
        data = pinned_download(downloads, item)
        kind = name.split('-')[0]
        if kind == 'llvm':
            _, wanted = mp4_trim_llvm.read_allowlist(repo / 'tools/release/llvm-allowlist.txt')
            with zipfile.ZipFile(io.BytesIO(data)) as z:
                have = mp4_trim_llvm.members(name, z)
                for rel, digest in wanted.items():
                    blob = z.read(have[rel])
                    if sha(blob) != digest:
                        raise ReleaseError('differs from the LLVM allowlist: ' + rel)
                    files['tools/llvm/' + rel] = (blob, 'Apache-2.0-with-LLVM-exception AND MinGW-w64-runtime')
            continue
        with zipfile.ZipFile(io.BytesIO(data)) as z:
            unused = UNUSED_PYTHON if kind == 'python' else frozenset()
            if gone := unused - set(z.namelist()):  # (another Python: look at the list again)
                raise ReleaseError('not in ' + name + ': ' + ', '.join(sorted(gone)))
            for e in z.infolist():
                # (for developers only, and half of the package's size: the import libraries and C headers of the wheels)
                if e.is_dir() or e.filename.endswith('.lib') or '/include/' in e.filename or e.filename in unused:
                    continue
                rel = 'tools/python/' + safe_rel(e.filename)
                if rel in files:
                    raise ReleaseError('twice: ' + rel)
                files[rel] = (z.read(e), licenses[kind])
    files['tools/python/python312._pth'] = (PTH, 'MIT')
    return files


def collect(repo, build, ffmpeg, dlls, art, downloads, sources_zip):
    """{path in the package: (bytes, license)}, without the GENERATED ones"""
    files = {HOST_MODULE: (read(build / HOST_MODULE), 'MIT')}
    files |= {n: (read(ffmpeg / n), 'LGPL-2.1') for n in FFMPEG_DLLS}
    files |= {n: (read(dlls / n), lic) for n, lic in OTHER_DLLS.items()}
    files |= {name: (read(repo / rel), 'DejaVu' if 'DejaVu' in rel else 'OFL-1.1')
              for rel, name in FONT_FILES if rel.startswith('third_party/fonts/')}
    files |= {'launcher-art/' + rel: (read(art / rel), ART_LICENSE) for rel in ART_FILES}
    files['LICENSE.txt'] = (text(repo / 'LICENSE'), 'MIT')
    pins = load_pins(repo)
    values = {'FFMPEG_CONFIGURE': './configure ' + pins['ffmpeg_configure']}
    rows = '\n'.join('| {part} | {use} | `{0}` | `{sha256}` | {url} |'.format(s['url'].rsplit('/', 1)[-1], **s)
                     for s in pins['sources'])
    release = repo / 'tools/release'
    for name in PLAYER_DOCS:
        files[name] = (text(release / name).replace(b'\n', b'\r\n'), 'MIT')
    files['ROLLBACK.cmd'] = (text(release / 'ROLLBACK.cmd').replace(b'\n', b'\r\n'), 'MIT')
    files['tools/emergency-rollback.ps1'] = (text(release / 'emergency-rollback.ps1'), 'MIT')
    files['THIRD_PARTY_NOTICES.md'] = (fill(text(release / 'THIRD_PARTY_NOTICES.md').decode(), **values), 'MIT')
    files['SOURCES.md'] = (fill(text(release / 'SOURCES.md').decode(), SOURCES_ZIP=sources_zip, SOURCES_TABLE=rows, **values), 'MIT')
    for name, rel in LICENSE_FILES:
        files['licenses/' + name] = (text(repo / rel), 'license-text')
    notices = text(repo / 'THIRD_PARTY_NOTICES.md').decode()
    for name, heading in NOTICE_SECTIONS.items():
        files['licenses/' + name] = (notice_section(notices, heading), 'license-text')
    for rel in [*GAMELIB_SRCS, *('tools/mp4inspect/' + s + '.py' for s in PREPARE_SCRIPTS), *BRIDGE_SRCS]:
        files['prepare/src/' + rel] = (read(repo / rel), 'MIT')
    for rel in VULKAN_HEADERS:
        files['prepare/src/' + rel] = (read(repo / rel), 'Apache-2.0')
    files['prepare/src/' + (BUILD_REL / IMPLIB_NAME).as_posix()] = (read(build / IMPLIB_NAME), 'MIT')
    return files | collect_tools(repo, downloads)


def generate(files):
    """The files made from the others: the program's identity, Prepare's manifest and the tools' inventory."""
    exe = files[HOST_MODULE][0]
    src = {rel.removeprefix('prepare/src/'): data for rel, (data, _) in files.items() if rel.startswith('prepare/src/')}
    gamelib_id = hashlib.sha256(b''.join(src[r] for r in GAMELIB_SRCS) + (GENFLAGS + '\n').encode()).hexdigest()[:16]
    if gamelib_id != IDENTITY[:16] or gamelib_id.encode() not in exe:
        raise ReleaseError('the program, the generator files and the identity ' + IDENTITY + ' do not belong together')
    if sha(src[(BUILD_REL / IMPLIB_NAME).as_posix()]) != IMPLIB_SHA256:
        raise ReleaseError('the import library is not the accepted one')
    def dump(o):
        return (json.dumps(o, indent=1) + '\n').encode()
    manifest = {'kind': mp4_bundle.KIND, 'version': mp4_bundle.VERSION, 'standalone': 1, 'gamelib_srcs': GAMELIB_SRCS,
                'genflags': GENFLAGS, 'gamelib_id': gamelib_id, 'program_identity': IDENTITY,
                'files': {rel: sha(src[rel]) for rel in sorted(src)}}
    return {HOST_MODULE + '.gamelib-id.json': dump({'schema': 1, 'identity': IDENTITY, 'exe_sha256': sha(exe)}),
            'prepare/manifest.json': dump(manifest),
            'tool-files.json': dump({rel: sha(data) for rel, (data, _) in sorted(files.items()) if rel.startswith('tools/')})}


def read_allowlist(path):
    """{path: (sha256, license)}"""
    out = {}
    for n, line in enumerate(text(path).decode().splitlines(), 1):
        if line and not line.startswith('#'):
            m = re.fullmatch(r'([0-9a-f]{64})  ([^\t]+)\t([^\t]+)', line)
            if not m or m.group(2) in out:
                raise ReleaseError(f'allowlist line {n} is malformed or repeated')
            out[safe_rel(m.group(2))] = (m.group(1), m.group(3))
    return out


def write_allowlist(path, files):
    rows = [f'{sha(data)}  {safe_rel(rel)}\t{lic}' for rel, (data, lic) in sorted(files.items())]
    Path(path).write_text('# Every file of the release: SHA-256, path, license (tools/mp4inspect/mp4_make_release.py)\n'
                          + '\n'.join(rows) + '\n', encoding='utf-8', newline='\n')


def check_allowlist(files, allowed):
    problems = ['not in the allowlist: ' + rel for rel in files if rel not in allowed]
    problems += ['in the allowlist but not in the package: ' + rel for rel in allowed if rel not in files]
    problems += ['differs from the allowlist: ' + rel for rel, (data, lic) in files.items()
                 if rel in allowed and allowed[rel] != (sha(data), lic)]
    if problems:
        raise ReleaseError(f'{len(problems)} problem(s): ' + '; '.join(sorted(problems)[:8]))


def private_strings(repo):
    """What must not be in any file: this PC's user folder and name, and the folder the program was built in."""
    home, words = Path.home(), {str(repo.resolve()), str(Path.home()), Path.home().name}
    for p in repo.resolve().parents:
        if len(p.parts) > 1 and p != home and p not in home.parents:
            words.add(str(p))
    return sorted(w for w in words if len(w) >= 5)


def scan(files, private=()):
    """Privacy scan: names and contents. A list of problems, empty when clean."""
    needles = {}
    for word in private:
        w = word.lower()
        for v in {w, w.replace('\\', '/'), w.replace('\\', '\\\\')}:
            needles[v.encode()] = needles[v.encode('utf-16-le')] = 'a private path or name'
    user = rb'[a-z]:(?:\\{1,2}|/)users(?:\\{1,2}|/)([a-z0-9][^\\/\s"\'<>|:*?\x00-\x1f\x7f-\xff]*)'
    problems = []
    for rel, data in files.items():
        if FORBIDDEN_NAMES.search(rel) or (rel.lower().startswith('launcher-art/') and rel not in ART):
            problems.append(rel + ': must never ship')
        if NVIDIA_NAMES.search(rel) or sha(data) in NVIDIA_HASHES:
            problems.append(rel + ': an NVIDIA file')
        low = data.lower()
        if IMPORT_TOOLS.search(rel) or b'libhac' in low or 'libhac'.encode('utf-16-le') in low:
            problems.append(rel + ': an import tool that decrypts')
        problems += [rel + ': ' + why for n, why in needles.items() if n in low]
        for blob in (low, low.replace(b'\0', b'')) if b'u\0s\0e\0r\0s\0' in low else (low,):
            problems += [rel + ': a user folder (' + m.group().decode() + ')' for m in re.finditer(user, blob)
                         if (rel, m.group().decode()) not in KNOWN_PATHS]
    return sorted(set(problems))


def module_imports(data):
    pe = int.from_bytes(data[0x3c:0x40], 'little')
    data = bytearray(data)
    data[pe + 23] |= 0x20  # (pe_metadata only takes DLLs, and the program's C++ export names are too long for it)
    data[pe + 136:pe + 144] = bytes(8)
    return pe_metadata(bytes(data))[1]


def check_closure(files):
    """Everything the program loads at its start is in the package or a part of Windows."""
    here = {rel.lower(): rel for rel in files if '/' not in rel and rel.endswith(('.dll', '.exe'))}
    for name, rel in here.items():
        try:
            imports = module_imports(files[rel])
        except (AbiError, IndexError):
            raise ReleaseError('not a 64-bit Windows program: ' + rel) from None
        for i in imports:
            if name.startswith('amd_') and i in VC_RUNTIME:
                continue
            if i not in here and i.removesuffix('.dll') not in SYSTEM_MODULES and not i.startswith(('api-ms-win-', 'ext-ms-')):
                raise ReleaseError(f'{rel} needs {i}, which is not in the package')


def check_notices(files, licenses):
    """Every license text the notices name is there, every one there is named, and every license used is known."""
    notices = files['THIRD_PARTY_NOTICES.md'].decode()
    named = set(re.findall(r'`(licenses/[^`]+)`', notices))
    have = {rel for rel in files if rel.startswith('licenses/')}
    if named != have:
        raise ReleaseError('THIRD_PARTY_NOTICES.md and licenses/ differ: ' + ', '.join(sorted(named ^ have)))
    for rel in re.findall(r'`((?:tools/|[A-Z][\w-]*\.txt)[^`]*[^`/])`', notices):
        if rel not in files:
            raise ReleaseError('THIRD_PARTY_NOTICES.md names a missing file: ' + rel)
    for rel in licenses:
        if rel.endswith('.dll') and '/' not in rel and f'`{rel}`' not in notices:
            raise ReleaseError('not in THIRD_PARTY_NOTICES.md: ' + rel)


def zip_bytes(top, files):
    """A ZIP that depends only on the names and contents."""
    out = io.BytesIO()
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for rel, data in sorted(files.items()):
            info = zipfile.ZipInfo(f'{top}/{rel}', (1980, 1, 1, 0, 0, 0))
            info.create_system, info.external_attr = 0, 0
            stored = rel.endswith(('.xz', '.gz', '.zst', '.zip'))
            info.compress_type = zipfile.ZIP_STORED if stored else zipfile.ZIP_DEFLATED
            z.writestr(info, data)
    return out.getvalue()


def make_sources(repo, folder, name):
    pins = load_pins(repo)
    files = {s['url'].rsplit('/', 1)[-1]: pinned_download(folder, s) for s in pins['sources']}
    files['build_deps_windows.sh'] = text(repo / 'tools/build_deps_windows.sh')
    lines = [f'Source code of the GPL and LGPL parts of {name} (its SOURCES.md explains each).', '']
    lines += [f"{s['url'].rsplit('/', 1)[-1]}\n  {s['part']}: {s['use']}\n  {s['url']}\n  SHA-256 {s['sha256']}\n" for s in pins['sources']]
    lines += ['build_deps_windows.sh\n  how FFmpeg was built; configure line:\n  ./configure ' + pins['ffmpeg_configure'], '']
    files['README.txt'] = '\n'.join(lines).replace('\n', '\r\n').encode()
    return files


def release_metadata(repo=REPO):
    """Schema v2 compatibility and trust metadata read deterministically from repository sources."""
    launcher = text(repo / 'runtime/ui/launcher.mm').decode()
    m = re.search(r'^#define\s+LARECOMP_VERSION\s+"([^"]+)"', launcher, re.M)
    if not m:
        raise ReleaseError('LARECOMP_VERSION not found in runtime/ui/launcher.mm')
    translator_blob = read(repo / 'runtime/nvn/maxwell/translate.c') + read(repo / 'runtime/nvn/maxwell/shader.h')
    return {
        'app_version': m.group(1),
        'package_format': 2,
        'gamelib_identity': IDENTITY,
        'implib_sha256': IMPLIB_SHA256,
        'shader_translator_id': sha(translator_blob)[:12],
        'dlaa_sdk_commit': mp4_dlaa_module.COMMIT,
        'install_layout_version': 2,
        'settings_schema': 1,
        'min_migrate_from_layout': 1,
        'trust_model': 'integrity_only_unsigned',
        'trust_note': 'Checksums verify package file integrity only; this local package is not cryptographically signed for publisher authentication.',
    }


def assemble(files, private, meta=None):
    """The checked package: {path: bytes} with the generated files."""
    licenses = {rel: lic for rel, (_, lic) in files.items()}
    generated = generate(files)
    out = {rel: data for rel, (data, _) in files.items()} | generated
    check_closure(out)
    check_notices(out, licenses)
    manifest = {'schema': 2, 'identity': IDENTITY, **(meta or release_metadata()),
                'files': [{'path': rel, 'bytes': len(out[rel]), 'sha256': sha(out[rel]), 'license': licenses.get(rel, 'MIT')}
                          for rel in sorted(out)]}
    out['release-manifest.json'] = (json.dumps(manifest, indent=1) + '\n').encode()
    out['SHA256SUMS'] = ''.join(f'{sha(out[rel])}  {rel}\n' for rel in sorted(out)).encode()
    if problems := scan(out, private):
        raise ReleaseError(f'privacy scan: {len(problems)} problem(s): ' + '; '.join(problems[:12]))
    return out


def make_release(a, repo=REPO):
    allowlist = repo / 'tools/release/release-allowlist.txt'
    files = collect(repo, a.build, a.ffmpeg, a.dlls, a.art, a.downloads, a.name + '-sources.zip')
    if a.write_allowlist:
        write_allowlist(allowlist, files)
    check_allowlist(files, read_allowlist(allowlist))
    package = assemble(files, private_strings(repo), release_metadata(repo))
    sources = make_sources(repo, a.sources, a.name)
    a.out.mkdir(parents=True, exist_ok=True)
    result = {'files': len(package), 'bytes': sum(map(len, package.values())), 'privacy_scan': 'clean', 'zips': {}}
    for name, content in ((a.name, package), (a.name + '-sources', sources)):
        data = zip_bytes(name, content)
        target = a.out / (name + '.zip')
        if target.exists() and target.read_bytes() != data:
            raise ReleaseError('a different file is already there: ' + str(target))
        target.write_bytes(data)
        result['zips'][target.name] = {'files': len(content), 'bytes': len(data), 'sha256': sha(data)}
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    for name in ('build', 'ffmpeg', 'dlls', 'art', 'downloads', 'sources', 'out'):
        ap.add_argument('--' + name, type=Path, required=True)
    ap.add_argument('--name', default='MP4ReCOMP-win-x64')
    ap.add_argument('--write-allowlist', action='store_true', help='take the files as they are now: review the diff')
    a = ap.parse_args()
    if not re.fullmatch(r'[A-Za-z0-9._-]+', a.name):
        ap.error('--name: letters, digits, . _ - only')
    try:
        print(json.dumps(make_release(a), indent=1))
        return 0
    except (ReleaseError, mp4_trim_llvm.TrimError, OSError, KeyError, zipfile.BadZipFile) as e:
        print('mp4_make_release: ' + (str(e) if not isinstance(e, KeyError) else 'missing ' + str(e)), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
