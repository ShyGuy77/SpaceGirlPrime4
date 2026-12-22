"""CODE-AUDIT-01E (AUD01-002B): Prepare outside the dev workspace.

An installation made by mp4_make_install.py carries Prepare's files next to the program:

    <install>/mp4recomp.exe (+ .gamelib-id.json, DLLs)
    <install>/tools/mp4exefs.exe, zaimport.exe
    <install>/prepare/manifest.json   what is in src/, with SHA-256s, and the game-library identity
    <install>/prepare/src/            a source-shaped tree: tools/ (Prepare scripts, the generator), runtime/ headers,
                                      tools/gamelib_entry.c, build/mp4-id1/mp4recomp.dll.a (the program's import library)
    <install>/prepare/work/           Prepare's private work (ExeFS modules, generated C, objects, the game DLL)
    <install>/prepare/game/           the game data (exefs/ + romfs.bin)
    <install>/prepare/status/         launcher-status.txt, prepare.log, receipts

src/ has no .git and no Makefile run: the identity (GAMELIB_ID) is computed here exactly as the Makefile does
(SHA-256 of the GAMELIB_SRCS files in Makefile order, then GENFLAGS and a newline, first 16 hex digits) and must equal
both the manifest's and the program's sidecar. The dev workspace keeps working as before (source/.git + make).
"""
import hashlib
import json
from pathlib import Path

KIND = 'mp4recomp-prepare-bundle'
VERSION = 1


class BundleError(Exception):
    pass


def sha_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def manifest_path(source):
    """source = <install>/prepare/src: its manifest is <install>/prepare/manifest.json."""
    return Path(source).parent / 'manifest.json'


def is_bundle(source):
    p = manifest_path(source)
    if p.is_symlink() or not p.is_file() or (Path(source) / '.git').exists():
        return False
    try:
        return json.loads(p.read_text(encoding='utf-8')).get('kind') == KIND
    except (OSError, ValueError):
        return False


def load(source):
    try:
        m = json.loads(manifest_path(source).read_text(encoding='utf-8'))
    except (OSError, ValueError):
        raise BundleError('PREPARE_FILES_DAMAGED') from None
    if m.get('kind') != KIND or m.get('version') != VERSION or not isinstance(m.get('files'), dict):
        raise BundleError('PREPARE_FILES_DAMAGED')
    return m


def gamelib_id(source, manifest):
    """GAMELIB_ID as the Makefile computes it, from the bundled files."""
    h = hashlib.sha256()
    for rel in manifest['gamelib_srcs']:
        p = Path(source) / rel
        if p.is_symlink() or not p.is_file():
            raise BundleError('PREPARE_FILES_DAMAGED')
        h.update(p.read_bytes())
    h.update((manifest['genflags'] + '\n').encode('utf-8'))  # (the Makefile's `echo '$(GENFLAGS)'`)
    return h.hexdigest()[:16]


def verify(source, full=True):
    """The manifest, every listed file's hash (full=True) and the identity; returns the manifest."""
    m = load(source)
    source = Path(source)
    if full:
        for rel, want in m['files'].items():
            p = source / rel
            if '..' in Path(rel).parts or p.is_symlink() or not p.is_file() or sha_file(p) != want:
                raise BundleError('PREPARE_FILES_DAMAGED')
    if gamelib_id(source, m) != m.get('gamelib_id'):
        raise BundleError('PREPARE_FILES_DAMAGED')
    return m
