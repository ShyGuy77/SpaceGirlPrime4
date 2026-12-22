#!/usr/bin/env python3
"""REL-01C: the release's compiler: only the files of LLVM-MinGW that the player's PC needs.

    python -B tools/mp4inspect/mp4_trim_llvm.py --zip llvm-mingw-<date>-ucrt-x86_64.zip --dest <new folder>
    python -B tools/mp4inspect/mp4_trim_llvm.py --zip <the same> --write-from <list of paths>     (makes the allowlist)

tools/release/llvm-allowlist.txt names the archive (its SHA-256) and every file taken from it (SHA-256, path). Anything
else in the archive stays out: busybox and its GPL tools, the bundled Python, lldb, the sanitizers and the
aarch64 / armv7 / i686 targets. A file that is missing or different stops the build, and --dest must be new.

What is in the list: the drivers (clang, clang++ for x86_64, lld) with their DLLs, the headers the generated game code,
tools/gamelib_entry.c and the optional DLAA bridge include, and the libraries and start-up objects their link lines name
(found with clang -M and -###). When one of those sources includes a new header, add it to the list.
"""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import sys
import zipfile

ALLOWLIST = Path(__file__).resolve().parents[1] / 'release' / 'llvm-allowlist.txt'


class TrimError(Exception):
    pass


def sha_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def safe_rel(name):
    p = PurePosixPath(name)
    if not name or p.is_absolute() or '\\' in name or ':' in name or '..' in p.parts or str(p) != name:
        raise TrimError('unsafe path: ' + name)
    return name


def read_allowlist(path):
    """({archive, archive-sha256}, {path: sha256})"""
    meta, files = {}, {}
    for n, line in enumerate(Path(path).read_text(encoding='utf-8').splitlines(), 1):
        if m := re.fullmatch(r'# (archive|archive-sha256): (\S+)', line):
            meta[m.group(1)] = m.group(2)
        elif line and not line.startswith('#'):
            m = re.fullmatch(r'([0-9a-f]{64})  (.+)', line)
            if not m or m.group(2) in files:
                raise TrimError(f'allowlist line {n} is malformed or repeated')
            files[safe_rel(m.group(2))] = m.group(1)
    if set(meta) != {'archive', 'archive-sha256'} or not files:
        raise TrimError('the allowlist names no archive or no files')
    return meta, files


def members(archive, z):
    """{path without the archive's top folder: zip entry}"""
    top = Path(archive).stem + '/'
    return {e.filename[len(top):]: e for e in z.infolist() if not e.is_dir() and e.filename.startswith(top)}


def trim(archive, dest, allowlist=ALLOWLIST):
    meta, files = read_allowlist(allowlist)
    if sha_file(archive) != meta['archive-sha256']:
        raise TrimError('not the pinned archive: ' + Path(archive).name)
    dest = Path(dest)
    if dest.exists():
        raise TrimError('the destination exists: ' + str(dest))
    with zipfile.ZipFile(archive) as z:
        have = members(archive, z)
        if missing := sorted(set(files) - set(have)):
            raise TrimError('not in the archive: ' + ', '.join(missing[:5]))
        for rel, want in sorted(files.items()):
            data = z.read(have[rel])
            if hashlib.sha256(data).hexdigest() != want:
                raise TrimError('differs from the allowlist: ' + rel)
            out = dest / rel
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(data)
        size = sum(have[rel].file_size for rel in files)
        return {'archive': meta['archive'], 'archive_sha256': meta['archive-sha256'], 'files': len(files), 'bytes': size,
                'archive_files': len(have), 'archive_bytes': sum(e.file_size for e in have.values())}


def write_allowlist(archive, wanted, out=ALLOWLIST):
    with zipfile.ZipFile(archive) as z:
        have = members(archive, z)
        rows = [f'{hashlib.sha256(z.read(have[safe_rel(rel)])).hexdigest()}  {rel}' for rel in sorted(set(wanted))]
    Path(out).write_text(
        '# Files of LLVM-MinGW in the MP4ReCOMP release (tools/mp4inspect/mp4_trim_llvm.py). Everything else stays out.\n'
        f'# archive: {Path(archive).name}\n# archive-sha256: {sha_file(archive)}\n' + '\n'.join(rows) + '\n',
        encoding='utf-8', newline='\n')
    return len(rows)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--zip', type=Path, required=True)
    ap.add_argument('--allowlist', type=Path, default=ALLOWLIST)
    what = ap.add_mutually_exclusive_group(required=True)
    what.add_argument('--dest', type=Path)
    what.add_argument('--write-from', type=Path, help='a text file of paths, one per line')
    a = ap.parse_args()
    try:
        if a.write_from:
            print(write_allowlist(a.zip, a.write_from.read_text(encoding='utf-8').split('\n')[:-1], a.allowlist), 'files')
        else:
            print(json.dumps(trim(a.zip, a.dest, a.allowlist), indent=1))
        return 0
    except (TrimError, OSError, KeyError, zipfile.BadZipFile) as e:
        print('mp4_trim_llvm: ' + str(e), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
