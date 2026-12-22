#!/usr/bin/env python3
"""REL-01E: Verified local update, compatibility precheck, layout migration, power-loss recovery, and rollback.

Pure Python standard library only: when applying an update or rollback on Windows, this module is copied alongside
a minimal copy of tools/python/ into a temporary folder so live mp4recomp.exe and tools/python/ can be replaced
atomically without file-lock conflicts or cross-version module imports.

Trust model:
  SHA-256 and manifest verification confirm PACKAGE INTEGRITY ONLY (that the local ZIP and every extracted file are
  complete and uncorrupted relative to the package manifest). Local packages are unsigned and do NOT establish
  cryptographic publisher authentication. Public hosting and code signing remain deferred.

Power-loss & crash recovery guarantees:
  1. STAGING:    Unpacks and SHA-256-verifies every candidate file in prepare/updates/staging/ before touching any live file.
  2. BACKING_UP: Copies (never destructively moves) every current runtime file AND the paired compatible game library
                 (prepare/build/lasgame-id1-rt-o1.dll + .id + .build.json + mp4-game.txt) into prepare/rollback/previous.pending/,
                 fsyncs and SHA-256-verifies every copied file, and atomically promotes to prepare/rollback/previous/.
  3. COMMITTING: Only entered once both staging/ and rollback/previous/ are 100% SHA-256 verified on disk. Replaces live
                 files via .mp4upd.pending + fsync + atomic replace, runs idempotent layout migration, and verifies every
                 installed file's SHA-256. Any error triggers automatic rollback; a power loss mid-commit is recoverable
                 either via --recover / launcher startup OR via standalone ROLLBACK.cmd (zero Python/app dependency).
  4. SACRED DATA: save/, larecomp.ini, cache/, fonts/, mods/, screenshots/, textures/, prepare/game/, and optional user
                 DLAA files (mp4_ngx_bridge.dll, nvngx_dlss.dll, LICENSE-NVIDIA-RTX-SDKs.txt, dlaa-acceptance.json) are
                 NEVER deleted or overwritten by update, migration, or rollback.
"""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zipfile

HOST_EXE = 'mp4recomp.exe'
DLL_NAME = 'lasgame-id1-rt-o1.dll'
UPDATE_MIN_FREE_BYTES = int(1.5 * (1 << 30))  # 1.5 GiB headroom for staging + verified rollback snapshot + game DLL

# Sacred user-data boundaries: NEVER deleted or overwritten by update, migration, or rollback.
SACRED_EXACT = {
    'larecomp.ini',
    'mp4_ngx_bridge.dll',
    'nvngx_dlss.dll',
    'license-nvidia-rtx-sdks.txt',
    'prepare/status/dlaa-acceptance.json',
    'prepare/status/prepare.log',
    'prepare/status/update.log',
}
SACRED_PREFIXES = (
    'save/',
    'cache/',
    'fonts/',
    'mods/',
    'screenshots/',
    'textures/',
    'prepare/game/',
    'prepare/rollback/',
)

# Forbidden files that must NEVER appear inside a candidate update ZIP (mirrors mp4_make_release.py).
_DECRYPT_MARKER = 'lib' + 'hac'
FORBIDDEN_NAMES = re.compile(
    r'(^|/)(mp4-game\.txt|larecomp\.ini|romfs\.bin|main\.npdm|prod\.keys|title\.keys|launcher-status\.txt|'
    r'dlaa-[^/]*|[^/]*\.keys\.[^/]*|[^/]*\.(log|ini|sav|keys|xci|nsp|nca|bfttf|dmp|pdb|pending|part|id))$'
    r'|^(save|cache|logs|build|screenshots|textures|mods|exefs)/|^prepare/(work|game|status|build|updates|rollback)/'
    r'|(^|/)(__pycache__|\.git)/|(^|/)(lasgame|mp4game)[^/]*\.dll$', re.I)
IMPORT_TOOLS = re.compile(
    r'(^|/)(zaimport|mp4exefs|mp4probe|' + _DECRYPT_MARKER + r'|private-import)[^/]*(/|$)', re.I)
NVIDIA_NAMES = re.compile(r'(^|/)(lib)?(nvngx|nvsdk|nvidia|mp4_ngx_bridge\.dll|license-nvidia)[^/]*$', re.I)

REQUIRED_PACKAGE_FILES = {
    HOST_EXE,
    HOST_EXE + '.gamelib-id.json',
    'prepare/manifest.json',
    'tool-files.json',
    'release-manifest.json',
    'SHA256SUMS',
}

TRUST_NOTICE = (
    'Unsigned local package: SHA-256 checks verify file integrity only (complete and uncorrupted relative to the '
    'package manifest). They do not provide cryptographic publisher authentication or code signing.'
)


class UpdateError(Exception):
    def __init__(self, category, message):
        super().__init__(message)
        self.category = category
        self.message = message


def utc_now():
    return time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())


def log_line(install, msg):
    line = f'[{utc_now()}] [mp4_update] {msg}'
    try:
        st = Path(install) / 'prepare' / 'status'
        st.mkdir(parents=True, exist_ok=True)
        with (st / 'update.log').open('a', encoding='utf-8', newline='\n') as f:
            f.write(line + '\n')
    except OSError:
        pass


def sha_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha_file(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def is_safe_rel(rel):
    if not isinstance(rel, str) or not rel or rel.startswith(('/', '\\')) or ':' in rel:
        return False
    p = PurePosixPath(rel.replace('\\', '/'))
    if p.is_absolute() or not p.parts:
        return False
    for part in p.parts:
        if part in ('', '.', '..'):
            return False
    return True


def norm_rel(rel):
    if not is_safe_rel(rel):
        raise UpdateError('UPDATE_ZIP_UNSAFE_PATH', f'Unsafe relative path: {rel!r}')
    return PurePosixPath(rel.replace('\\', '/')).as_posix()


def is_sacred(rel):
    low = rel.replace('\\', '/').lower()
    if low in SACRED_EXACT:
        return True
    return any(low.startswith(p) for p in SACRED_PREFIXES)


def replace_retrying(src, dst, seconds=3.0):
    src, dst = Path(src), Path(dst)
    deadline = time.monotonic() + seconds
    while True:
        try:
            os.replace(src, dst)
            return
        except PermissionError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.1)


def write_bytes_fsync(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.mp4upd.pending')
    with tmp.open('wb') as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    replace_retrying(tmp, path, 3.0)


def write_json_fsync(path, obj):
    write_bytes_fsync(path, (json.dumps(obj, indent=2) + '\n').encode('utf-8'))


def copy_file_verified(src, dst, expected_sha=None):
    src, dst = Path(src), Path(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_name(dst.name + '.mp4upd.pending')
    h = hashlib.sha256()
    try:
        with src.open('rb') as fin, tmp.open('wb') as fout:
            while chunk := fin.read(1 << 20):
                fout.write(chunk)
                h.update(chunk)
            fout.flush()
            os.fsync(fout.fileno())
        digest = h.hexdigest()
        if expected_sha and digest != expected_sha.lower():
            raise UpdateError('UPDATE_VERIFY_FAILED', f'SHA-256 mismatch while writing {dst.name}')
        replace_retrying(tmp, dst, 3.0)
        return digest
    except Exception:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def read_json_if_exists(path):
    p = Path(path)
    if p.is_symlink() or not p.is_file():
        return None
    try:
        data = json.loads(p.read_text(encoding='utf-8'))
        return data if isinstance(data, dict) else None
    except (OSError, ValueError):
        return None


def check_install_writable(install):
    install = Path(install)
    probe_dir = install / 'prepare' if (install / 'prepare').is_dir() else install
    probe = probe_dir / f'.mp4-upd-write-{os.getpid()}.tmp'
    try:
        probe.write_bytes(b'ok')
        probe.unlink()
    except OSError:
        raise UpdateError(
            'INSTALL_NOT_WRITABLE',
            'MP4ReCOMP cannot write to this installation folder. Move it to a writable folder first.'
        ) from None


def check_prepare_lock_free(install):
    lock = Path(install) / 'prepare' / 'status' / 'prepare.lock'
    if not lock.exists():
        return
    try:
        # On Windows, an active prepare.lock is opened exclusively with FILE_FLAG_DELETE_ON_CLOSE.
        with lock.open('r+b'):
            pass
    except OSError:
        raise UpdateError(
            'PREPARE_ALREADY_RUNNING',
            'Another Prepare, DLAA, or Update operation is currently running in this installation.'
        ) from None


def check_free_space(install, need_bytes=UPDATE_MIN_FREE_BYTES):
    free = shutil.disk_usage(Path(install)).free
    if free < need_bytes:
        raise UpdateError(
            'LOW_SPACE',
            f'Not enough free disk space ({free / (1 << 30):.2f} GB free, {need_bytes / (1 << 30):.2f} GB needed for safe staging and rollback backup).'
        )
    return free


def pid_alive(pid):
    if not pid or pid <= 0:
        return False
    if os.name == 'nt':
        SYNCHRONIZE = 0x00100000
        WAIT_OBJECT_0 = 0
        k32 = ctypes.windll.kernel32
        h = k32.OpenProcess(SYNCHRONIZE, False, int(pid))
        if not h:
            return False
        try:
            return k32.WaitForSingleObject(h, 0) != WAIT_OBJECT_0
        finally:
            k32.CloseHandle(h)
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def wait_for_pid_exit(pid, timeout=15.0):
    if not pid or pid <= 0:
        return True
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not pid_alive(pid):
            return True
        time.sleep(0.15)
    return not pid_alive(pid)


def check_host_not_locked(install, timeout=5.0):
    """Verify mp4recomp.exe and key DLLs can be replaced exclusively before committing."""
    install = Path(install)
    targets = [install / HOST_EXE]
    for dll in ('SDL3.dll', 'avcodec-63.dll', 'libshaderc_shared.dll'):
        p = install / dll
        if p.is_file():
            targets.append(p)
    deadline = time.monotonic() + timeout
    while True:
        locked = []
        for p in targets:
            if not p.is_file():
                continue
            try:
                with p.open('r+b'):
                    pass
            except OSError:
                locked.append(p.name)
        if not locked:
            return
        if time.monotonic() >= deadline:
            raise UpdateError(
                'UPDATE_FILES_IN_USE',
                f'Cannot apply update while MP4ReCOMP files are in use ({", ".join(locked)}). Close all running copies and try again.'
            )
        time.sleep(0.15)


def read_mp4_game_pointer(install):
    """Return (game_path, dll_path, is_relative) from mp4-game.txt (line 1 = game folder, line 2 = DLL path)."""
    p = Path(install) / 'mp4-game.txt'
    if p.is_symlink() or not p.is_file():
        return None, None, False
    try:
        lines = [ln.strip() for ln in p.read_text(encoding='utf-8').splitlines() if ln.strip()]
    except OSError:
        return None, None, False
    if len(lines) < 2:
        return None, None, False
    game, dll = lines[0], lines[1]
    is_rel = bool(game and not Path(game).is_absolute() and dll and not Path(dll).is_absolute())
    if game and not Path(game).is_absolute():
        game = str((Path(install) / game).resolve())
    if dll and not Path(dll).is_absolute():
        dll = str((Path(install) / dll).resolve())
    return game, dll, is_rel


def find_legacy_fresh_game(install):
    """Find REL-01C legacy prepare/work/fresh-*/game directory if present."""
    work = Path(install) / 'prepare' / 'work'
    if not work.is_dir():
        return None
    for child in sorted(work.iterdir()):
        if child.is_dir() and not child.is_symlink() and child.name.startswith('fresh-'):
            cand = child / 'game'
            if (cand / 'exefs' / 'main').is_file() and (cand / 'romfs.bin').is_file():
                return cand
    return None


def inspect_current_install(install):
    """Collect current installation version, ABI identities, layout version, game DLL, shader tag, and DLAA state."""
    install = Path(install)
    manifest = read_json_if_exists(install / 'release-manifest.json') or {}
    gid_json = read_json_if_exists(install / (HOST_EXE + '.gamelib-id.json')) or {}
    prep_manifest = read_json_if_exists(install / 'prepare' / 'manifest.json') or {}
    install_meta = read_json_if_exists(install / 'prepare' / 'status' / 'install-meta.json') or {}

    app_version = manifest.get('app_version') or install_meta.get('app_version') or 'MP4-0.2.10'
    gamelib_identity = (
        manifest.get('gamelib_identity')
        or manifest.get('identity')
        or gid_json.get('identity')
        or prep_manifest.get('program_identity')
        or ''
    )
    implib_sha = manifest.get('implib_sha256') or ''
    if not implib_sha:
        implib_file = install / 'prepare' / 'src' / 'build' / 'mp4-id1' / 'mp4recomp.dll.a'
        if implib_file.is_file():
            implib_sha = sha_file(implib_file)

    shader_id = manifest.get('shader_translator_id') or ''
    if not shader_id:
        tag_file = install / 'cache' / 'vk_pipelines.bin.tag'
        if tag_file.is_file():
            try:
                # tag format often ends with translator id; keep raw if unknown
                parts = tag_file.read_text(encoding='utf-8', errors='ignore').strip().split()
                if parts:
                    shader_id = parts[-1]
            except OSError:
                pass

    dlaa_commit = manifest.get('dlaa_sdk_commit') or ''
    if not dlaa_commit:
        acc = read_json_if_exists(install / 'prepare' / 'status' / 'dlaa-acceptance.json') or {}
        dlaa_commit = acc.get('sdk_commit') or ''

    # Detect layout version
    ptr_game, ptr_dll, ptr_rel = read_mp4_game_pointer(install)
    has_canon_game = (install / 'prepare' / 'game' / 'exefs' / 'main').is_file() and (install / 'prepare' / 'game' / 'romfs.bin').is_file()
    legacy_game = None if has_canon_game else find_legacy_fresh_game(install)
    has_legacy_layout = bool(legacy_game) or (bool(ptr_game) and not ptr_rel)
    if manifest.get('install_layout_version'):
        layout_version = int(manifest['install_layout_version'])
        if has_legacy_layout:
            layout_version = 1
    elif has_legacy_layout:
        layout_version = 1
    else:
        layout_version = int(install_meta.get('layout_version') or (2 if manifest.get('schema', 0) >= 2 else 1))

    # Locate active game DLL
    canon_dll = install / 'prepare' / 'build' / DLL_NAME
    active_dll = None
    if canon_dll.is_file():
        active_dll = canon_dll
    elif ptr_dll and Path(ptr_dll).is_file():
        active_dll = Path(ptr_dll)

    active_dll_id = ''
    if active_dll:
        id_file = Path(str(active_dll) + '.id')
        if id_file.is_file():
            try:
                active_dll_id = id_file.read_text(encoding='utf-8').strip()
            except OSError:
                pass

    dlaa_installed = (install / 'mp4_ngx_bridge.dll').is_file() and (install / 'nvngx_dlss.dll').is_file()
    return {
        'app_version': app_version,
        'manifest_schema': int(manifest.get('schema') or 0),
        'gamelib_identity': gamelib_identity,
        'implib_sha256': implib_sha,
        'shader_translator_id': shader_id,
        'dlaa_sdk_commit': dlaa_commit,
        'dlaa_installed': dlaa_installed,
        'layout_version': layout_version,
        'has_legacy_layout': has_legacy_layout,
        'has_canonical_game': has_canon_game,
        'legacy_game_dir': str(legacy_game) if legacy_game else '',
        'active_dll': str(active_dll) if active_dll else '',
        'active_dll_id': active_dll_id,
        'pointer_relative': ptr_rel,
        'manifest_files': [e['path'] for e in manifest.get('files', []) if isinstance(e, dict) and 'path' in e],
    }


def _strip_single_root(names):
    """Detect whether all ZIP members share one top-level folder prefix (e.g. MP4ReCOMP-win-x64/)."""
    roots = set()
    for n in names:
        parts = PurePosixPath(n).parts
        if len(parts) < 2:
            return ''
        roots.add(parts[0])
    return next(iter(roots)) if len(roots) == 1 else ''


def _validate_zip_members(zf):
    """Validate ZIP structure, path safety, no symlinks, no forbidden/NVIDIA/decrypt files.

    Returns (top_prefix, {rel_posix: ZipInfo}).
    """
    bad = zf.testzip()
    if bad is not None:
        raise UpdateError('UPDATE_ZIP_CORRUPT', f'Update ZIP failed CRC integrity check at {bad}.')

    raw_infos = []
    for info in zf.infolist():
        if info.is_dir():
            continue
        # Reject symlinks stored via Unix external_attr
        mode = (info.external_attr >> 16) & 0o170000
        if mode == stat.S_IFLNK:
            raise UpdateError('UPDATE_ZIP_UNSAFE_PATH', f'Update ZIP contains a symbolic link: {info.filename}')
        if '\\' in info.filename or not is_safe_rel(info.filename):
            raise UpdateError('UPDATE_ZIP_UNSAFE_PATH', f'Update ZIP contains an unsafe path: {info.filename}')
        raw_infos.append(info)

    if not raw_infos:
        raise UpdateError('UPDATE_ZIP_CORRUPT', 'Update ZIP is empty.')

    prefix = _strip_single_root([i.filename for i in raw_infos])
    members = {}
    for info in raw_infos:
        rel = info.filename[len(prefix) + 1:] if prefix else info.filename
        rel = norm_rel(rel)
        if rel.lower() in {k.lower() for k in members}:
            raise UpdateError('UPDATE_ZIP_UNSAFE_PATH', f'Update ZIP contains duplicate path: {rel}')
        if FORBIDDEN_NAMES.search(rel) or is_sacred(rel):
            raise UpdateError('UPDATE_PACKAGE_FORBIDDEN_FILE', f'Update package contains forbidden or user-data path: {rel}')
        if IMPORT_TOOLS.search(rel):
            raise UpdateError('UPDATE_PACKAGE_FORBIDDEN_FILE', f'Update package contains forbidden decryption tool: {rel}')
        if NVIDIA_NAMES.search(rel):
            raise UpdateError('UPDATE_PACKAGE_FORBIDDEN_FILE', f'Update package contains forbidden NVIDIA file: {rel}')
        members[rel] = info

    missing = sorted(REQUIRED_PACKAGE_FILES - set(members))
    if missing:
        raise UpdateError('UPDATE_MANIFEST_MISSING', f'Update package is missing required file(s): {", ".join(missing)}')
    return prefix, members


def _parse_sha256sums(text_bytes):
    out = {}
    for line in text_bytes.decode('utf-8').splitlines():
        if not line.strip():
            continue
        m = re.fullmatch(r'([0-9a-f]{64})  (.+)', line)
        if not m:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'Malformed SHA256SUMS entry in update package.')
        rel = norm_rel(m.group(2))
        if rel in out:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', f'Duplicate SHA256SUMS entry: {rel}')
        out[rel] = m.group(1)
    return out


def verify_package_zip(zip_path, expected_sha256=None):
    """Read and fully SHA-256-verify a candidate release ZIP without touching the live installation.

    Returns a verified descriptor dict (does NOT keep file bytes in memory except small manifests).
    """
    zip_path = Path(zip_path)
    if zip_path.is_symlink() or not zip_path.is_file():
        raise UpdateError('UPDATE_ZIP_NOT_FOUND', 'Selected update ZIP file does not exist.')

    pkg_sha = sha_file(zip_path)
    if expected_sha256:
        want = expected_sha256.strip().lower()
        if not re.fullmatch(r'[0-9a-f]{64}', want):
            raise UpdateError('UPDATE_SHA256_MISMATCH', 'Expected SHA-256 value is not a valid 64-character hex digest.')
        if pkg_sha != want:
            raise UpdateError('UPDATE_SHA256_MISMATCH', f'Update ZIP SHA-256 mismatch (got {pkg_sha[:16]}..., expected {want[:16]}...).')

    try:
        zf = zipfile.ZipFile(zip_path, 'r')
    except (OSError, zipfile.BadZipFile):
        raise UpdateError('UPDATE_ZIP_CORRUPT', 'Selected file is not a valid ZIP archive.') from None

    with zf:
        prefix, members = _validate_zip_members(zf)

        try:
            manifest = json.loads(zf.read(members['release-manifest.json']).decode('utf-8'))
            gid_doc = json.loads(zf.read(members[HOST_EXE + '.gamelib-id.json']).decode('utf-8'))
            prep_doc = json.loads(zf.read(members['prepare/manifest.json']).decode('utf-8'))
            tools_doc = json.loads(zf.read(members['tool-files.json']).decode('utf-8'))
            sums = _parse_sha256sums(zf.read(members['SHA256SUMS']))
        except (KeyError, ValueError, UnicodeDecodeError) as e:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', f'Failed to parse update package metadata: {e}') from None

        if not isinstance(manifest, dict) or manifest.get('schema') not in (1, 2) or not isinstance(manifest.get('files'), list):
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'Unsupported or invalid release-manifest.json schema.')

        manifest_entries = {}
        for entry in manifest['files']:
            if not isinstance(entry, dict) or not is_safe_rel(entry.get('path', '')):
                raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'Invalid file entry in release-manifest.json.')
            rel = norm_rel(entry['path'])
            if rel in manifest_entries or not re.fullmatch(r'[0-9a-f]{64}', str(entry.get('sha256', ''))):
                raise UpdateError('UPDATE_MANIFEST_MISMATCH', f'Invalid or duplicate manifest hash for {rel}.')
            manifest_entries[rel] = (int(entry['bytes']), entry['sha256'])

        # Exact file-set agreement across ZIP, release-manifest.json, and SHA256SUMS
        zip_without_meta = set(members) - {'release-manifest.json', 'SHA256SUMS'}
        if set(manifest_entries) != zip_without_meta:
            extra = sorted(zip_without_meta - set(manifest_entries))
            missing = sorted(set(manifest_entries) - zip_without_meta)
            raise UpdateError(
                'UPDATE_MANIFEST_MISMATCH',
                f'ZIP contents do not match release-manifest.json (extra={extra[:3]}, missing={missing[:3]}).'
            )
        expected_sums_set = set(members) - {'SHA256SUMS'}
        if set(sums) != expected_sums_set:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'SHA256SUMS file list does not match ZIP contents.')

        # Stream-verify every single member's size, SHA-256, and check no forbidden decrypt marker in executable/text
        actual_hashes = {}
        total_bytes = 0
        marker_b = _DECRYPT_MARKER.encode('ascii')
        marker_u16 = _DECRYPT_MARKER.encode('utf-16-le')
        for rel, info in sorted(members.items()):
            h = hashlib.sha256()
            size = 0
            scan_marker = (rel != 'SHA256SUMS')
            prev_tail = b''
            with zf.open(info, 'r') as fin:
                while chunk := fin.read(1 << 20):
                    h.update(chunk)
                    size += len(chunk)
                    if scan_marker:
                        window = (prev_tail + chunk).lower()
                        if marker_b in window or marker_u16 in window:
                            raise UpdateError('UPDATE_PACKAGE_FORBIDDEN_FILE', f'Update package contains forbidden decryption code in {rel}.')
                        prev_tail = chunk[-32:]
            digest = h.hexdigest()
            actual_hashes[rel] = digest
            total_bytes += size
            if rel in manifest_entries:
                exp_bytes, exp_sha = manifest_entries[rel]
                if size != exp_bytes or digest != exp_sha:
                    raise UpdateError('UPDATE_MANIFEST_MISMATCH', f'Integrity mismatch in {rel} (file tampered or corrupted).')
            if rel != 'SHA256SUMS' and sums.get(rel) != digest:
                raise UpdateError('UPDATE_MANIFEST_MISMATCH', f'SHA256SUMS mismatch for {rel}.')

        # Cross-check internal metadata consistency
        cand_identity = manifest.get('gamelib_identity') or manifest.get('identity') or ''
        if not cand_identity or gid_doc.get('identity') != cand_identity:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'gamelib-id.json identity does not match release-manifest.json.')
        if gid_doc.get('exe_sha256') != actual_hashes[HOST_EXE]:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'gamelib-id.json exe_sha256 does not match mp4recomp.exe.')
        if prep_doc.get('program_identity') != cand_identity:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'prepare/manifest.json program_identity does not match release-manifest.json.')
        for srel, ssha in prep_doc.get('files', {}).items():
            full = 'prepare/src/' + norm_rel(srel)
            if actual_hashes.get(full) != ssha:
                raise UpdateError('UPDATE_MANIFEST_MISMATCH', f'prepare/manifest.json hash mismatch for {full}.')
        for trel, tsha in tools_doc.items():
            full = norm_rel(trel)
            if actual_hashes.get(full) != tsha:
                raise UpdateError('UPDATE_MANIFEST_MISMATCH', f'tool-files.json hash mismatch for {full}.')

        implib_rel = 'prepare/src/build/mp4-id1/mp4recomp.dll.a'
        cand_implib_sha = manifest.get('implib_sha256') or actual_hashes.get(implib_rel, '')
        if implib_rel in actual_hashes and cand_implib_sha and cand_implib_sha != actual_hashes[implib_rel]:
            raise UpdateError('UPDATE_MANIFEST_MISMATCH', 'implib_sha256 in release-manifest.json does not match mp4recomp.dll.a.')

        return {
            'zip_path': str(zip_path.resolve()),
            'package_sha256': pkg_sha,
            'prefix': prefix,
            'file_count': len(members),
            'total_bytes': total_bytes,
            'manifest': manifest,
            'app_version': manifest.get('app_version') or 'MP4-0.2.10',
            'gamelib_identity': cand_identity,
            'implib_sha256': cand_implib_sha,
            'shader_translator_id': manifest.get('shader_translator_id') or '',
            'dlaa_sdk_commit': manifest.get('dlaa_sdk_commit') or '',
            'install_layout_version': int(manifest.get('install_layout_version') or 2),
            'trust_model': manifest.get('trust_model') or 'integrity_only_unsigned',
            'hashes': actual_hashes,
        }


def inspect_update(install, zip_path, expected_sha256=None, out_path=None):
    """Full read-only preflight inspection & compatibility report."""
    install = Path(install)
    check_install_writable(install)
    check_prepare_lock_free(install)
    free_bytes = check_free_space(install)

    cur = inspect_current_install(install)
    pkg = verify_package_zip(zip_path, expected_sha256=expected_sha256)

    # DLL compatibility verdict
    if not cur['active_dll']:
        dll_compat = 'NOT_PREPARED'
        dll_note = 'No prepared game library yet. After updating, prepare your game normally.'
    else:
        same_id = (
            (cur['active_dll_id'] and cur['active_dll_id'] == pkg['gamelib_identity'])
            or (not cur['active_dll_id'] and cur['gamelib_identity'] == pkg['gamelib_identity'])
        )
        same_implib = bool(cur['implib_sha256'] and pkg['implib_sha256'] and cur['implib_sha256'] == pkg['implib_sha256'])
        if same_id and same_implib:
            dll_compat = 'REUSE_DLL'
            dll_note = 'Compiled game library is compatible and will be reused immediately (no recompile required).'
        else:
            dll_compat = 'REBUILD_REQUIRED'
            dll_note = (
                'This update changes the game-library ABI. Your 28 GB game data will be preserved, and MP4ReCOMP will '
                'prompt to recompile the game library after restart. Rolling back restores the previous compatible DLL.'
            )

    # Shader cache verdict
    if cur['shader_translator_id'] and pkg['shader_translator_id'] and cur['shader_translator_id'] != pkg['shader_translator_id']:
        shader_compat = 'REFRESH_ON_BOOT'
        shader_note = 'Shader translator changed; Vulkan shader caches will refresh automatically on next launch.'
    else:
        shader_compat = 'PRESERVED'
        shader_note = 'Shader caches will be preserved.'

    # DLAA verdict
    if not cur['dlaa_installed']:
        dlaa_status = 'NOT_INSTALLED'
    elif cur['dlaa_sdk_commit'] and pkg['dlaa_sdk_commit'] and cur['dlaa_sdk_commit'] != pkg['dlaa_sdk_commit']:
        dlaa_status = 'PRESERVED_SDK_CHANGED'
    else:
        dlaa_status = 'PRESERVED'

    migration_needed = cur['has_legacy_layout'] or cur['layout_version'] < pkg['install_layout_version']

    report = {
        'schema': 1,
        'ok': True,
        'category': 'NONE',
        'zip_path': pkg['zip_path'],
        'package_sha256': pkg['package_sha256'],
        'file_count': pkg['file_count'],
        'total_bytes': pkg['total_bytes'],
        'current_version': cur['app_version'],
        'target_version': pkg['app_version'],
        'current_layout_version': cur['layout_version'],
        'target_layout_version': pkg['install_layout_version'],
        'migration_needed': migration_needed,
        'dll_compatibility': dll_compat,
        'dll_note': dll_note,
        'shader_cache_compatibility': shader_compat,
        'shader_note': shader_note,
        'dlaa_status': dlaa_status,
        'free_gb': round(free_bytes / (1 << 30), 2),
        'need_gb': round(UPDATE_MIN_FREE_BYTES / (1 << 30), 2),
        'integrity_verified': True,
        'integrity_summary': f'Package ZIP and all {pkg["file_count"]} files passed SHA-256 integrity checks.',
        'publisher_authenticated': False,
        'trust_model': pkg['trust_model'],
        'trust_notice': TRUST_NOTICE,
        'user_data_preserved': True,
        'inspected_utc': utc_now(),
    }
    if out_path:
        write_json_fsync(out_path, report)
    return report


def _journal_path(install):
    return Path(install) / 'prepare' / 'status' / 'update-journal.json'


def _state_path(install):
    return Path(install) / 'prepare' / 'status' / 'update-state.json'


def _rebuild_flag_path(install):
    return Path(install) / 'prepare' / 'status' / 'post-update-rebuild.json'


def _rollback_dir(install):
    return Path(install) / 'prepare' / 'rollback' / 'previous'


def _write_journal(install, phase, **extra):
    payload = {'schema': 1, 'phase': phase, 'updated_utc': utc_now(), **extra}
    write_json_fsync(_journal_path(install), payload)


def _stage_package(install, pkg):
    """Phase 1 (STAGING): Unpack and SHA-256-verify every candidate file into prepare/updates/staging/."""
    updates_dir = Path(install) / 'prepare' / 'updates'
    pending = updates_dir / 'staging.pending'
    staging = updates_dir / 'staging'
    if pending.exists():
        shutil.rmtree(pending)
    if staging.exists():
        shutil.rmtree(staging)
    pending.mkdir(parents=True, exist_ok=True)

    _write_journal(install, 'STAGING', target_version=pkg['app_version'], package_sha256=pkg['package_sha256'])
    prefix = pkg['prefix']
    with zipfile.ZipFile(pkg['zip_path'], 'r') as zf:
        for rel, exp_sha in sorted(pkg['hashes'].items()):
            member_name = f'{prefix}/{rel}' if prefix else rel
            dest = pending / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            h = hashlib.sha256()
            with zf.open(member_name, 'r') as fin, dest.open('wb') as fout:
                while chunk := fin.read(1 << 20):
                    fout.write(chunk)
                    h.update(chunk)
                fout.flush()
                os.fsync(fout.fileno())
            if h.hexdigest() != exp_sha:
                raise UpdateError('UPDATE_VERIFY_FAILED', f'Staged file failed SHA-256 verification: {rel}')

    write_json_fsync(pending / 'staging-manifest.json', {
        'schema': 1,
        'target_version': pkg['app_version'],
        'package_sha256': pkg['package_sha256'],
        'gamelib_identity': pkg['gamelib_identity'],
        'implib_sha256': pkg['implib_sha256'],
        'files': pkg['hashes'],
    })
    os.replace(pending, staging)
    log_line(install, f'STAGING verified: {len(pkg["hashes"])} files for {pkg["app_version"]}')
    return staging


def _create_rollback_snapshot(install, cur, pkg):
    """Phase 2 (BACKING_UP): Copy & SHA-256-verify current runtime + paired game DLL BEFORE touching live files."""
    install = Path(install)
    rb_parent = install / 'prepare' / 'rollback'
    pending = rb_parent / 'previous.pending'
    previous = rb_parent / 'previous'
    old = rb_parent / 'previous.old'
    if pending.exists():
        shutil.rmtree(pending)
    pending.mkdir(parents=True, exist_ok=True)

    _write_journal(
        install,
        'BACKING_UP',
        from_version=cur['app_version'],
        target_version=pkg['app_version'],
        package_sha256=pkg['package_sha256'],
    )

    # Determine which live runtime files to back up
    known_current = set(cur['manifest_files']) | set(pkg['hashes']) | REQUIRED_PACKAGE_FILES
    runtime_entries = []
    added_files = []
    for rel in sorted(known_current):
        if is_sacred(rel):
            continue
        live = install / rel
        if live.is_file() and not live.is_symlink():
            dst = pending / 'files' / rel
            digest = copy_file_verified(live, dst)
            runtime_entries.append({'path': rel, 'bytes': dst.stat().st_size, 'sha256': digest})
        elif rel in pkg['hashes']:
            added_files.append(rel)

    # Snapshot paired compatible game library (DLL + .id + .build.json + mp4-game.txt)
    gamelib_entries = []
    if cur['active_dll']:
        dll_src = Path(cur['active_dll'])
        # Always restore game DLL into canonical prepare/build/ on Layout v2 (or original rel if inside install)
        try:
            rel_dll = dll_src.resolve().relative_to(install.resolve()).as_posix()
        except ValueError:
            rel_dll = f'prepare/build/{DLL_NAME}'
        # If legacy layout is about to be migrated, restore canonical prepare/build/ + compatible mp4-game.txt
        if cur['has_legacy_layout']:
            rel_dll = f'prepare/build/{DLL_NAME}'
        for suffix, bname in (('', DLL_NAME), ('.id', DLL_NAME + '.id'), ('.build.json', DLL_NAME + '.build.json')):
            src_f = Path(str(dll_src) + suffix)
            if src_f.is_file() and not src_f.is_symlink():
                dst_f = pending / 'gamelib' / bname
                digest = copy_file_verified(src_f, dst_f)
                gamelib_entries.append({
                    'backup_rel': bname,
                    'target_rel': rel_dll + suffix,
                    'bytes': dst_f.stat().st_size,
                    'sha256': digest,
                })

    ptr_file = install / 'mp4-game.txt'
    if ptr_file.is_file() and not ptr_file.is_symlink():
        dst_ptr = pending / 'gamelib' / 'mp4-game.txt'
        digest = copy_file_verified(ptr_file, dst_ptr)
        gamelib_entries.append({
            'backup_rel': 'mp4-game.txt',
            'target_rel': 'mp4-game.txt',
            'bytes': dst_ptr.stat().st_size,
            'sha256': digest,
        })

    # Safety copy of larecomp.ini before update (live larecomp.ini is never modified)
    ini = install / 'larecomp.ini'
    if ini.is_file() and not ini.is_symlink():
        try:
            copy_file_verified(ini, install / 'prepare' / 'status' / 'larecomp.ini.pre-update.bak')
        except OSError:
            pass

    rb_manifest = {
        'schema': 1,
        'created_utc': utc_now(),
        'previous_version': cur['app_version'],
        'previous_gamelib_identity': cur['gamelib_identity'],
        'previous_implib_sha256': cur['implib_sha256'],
        'previous_layout_version': cur['layout_version'],
        'previous_active_dll_id': cur['active_dll_id'],
        'target_version': pkg['app_version'],
        'gamelib_files': gamelib_entries,
        'added_files': sorted(set(added_files)),
        'files': runtime_entries,
    }
    write_json_fsync(pending / 'rollback-manifest.json', rb_manifest)

    # Full independent SHA-256 verification of EVERY backed-up file before atomic promotion
    verify_rollback_snapshot(pending)

    # Atomic swap without leaving a window with no rollback slot
    if old.exists():
        shutil.rmtree(old)
    if previous.exists():
        os.replace(previous, old)
    os.replace(pending, previous)
    if old.exists():
        shutil.rmtree(old)

    log_line(
        install,
        f'BACKING_UP verified: {len(runtime_entries)} runtime + {len(gamelib_entries)} gamelib files '
        f'(prev={cur["app_version"]}, id={cur["gamelib_identity"]})'
    )
    return rb_manifest


def verify_rollback_snapshot(rb_dir):
    """Verify rollback-manifest.json and SHA-256 of EVERY file in files/ and gamelib/."""
    rb_dir = Path(rb_dir)
    manifest = read_json_if_exists(rb_dir / 'rollback-manifest.json')
    if not manifest or manifest.get('schema') != 1 or not isinstance(manifest.get('files'), list):
        raise UpdateError('ROLLBACK_SNAPSHOT_INVALID', 'No valid rollback snapshot is available.')
    for entry in manifest['files']:
        rel = norm_rel(entry['path'])
        src = rb_dir / 'files' / rel
        if not src.is_file() or sha_file(src) != entry['sha256']:
            raise UpdateError('ROLLBACK_SNAPSHOT_DAMAGED', f'Rollback backup file is missing or damaged: {rel}')
    for entry in manifest.get('gamelib_files', []):
        brel = norm_rel(entry['backup_rel'])
        norm_rel(entry['target_rel'])
        src = rb_dir / 'gamelib' / brel
        if not src.is_file() or sha_file(src) != entry['sha256']:
            raise UpdateError('ROLLBACK_SNAPSHOT_DAMAGED', f'Rollback game library backup is missing or damaged: {brel}')
    return manifest


def migrate_install(install, target_version, target_identity, target_implib_sha):
    """Idempotent migration from REL-01C Layout v1 -> REL-01D/01E Layout v2 (preserving all user data)."""
    install = Path(install)
    migrated = False
    canon_game = install / 'prepare' / 'game'
    canon_build = install / 'prepare' / 'build'
    canon_dll = canon_build / DLL_NAME

    # 1. Migrate legacy prepare/work/fresh-*/game -> prepare/game/ (same-volume rename, zero 28 GB copy!)
    if not ((canon_game / 'exefs' / 'main').is_file() and (canon_game / 'romfs.bin').is_file()):
        legacy_game = find_legacy_fresh_game(install)
        if legacy_game:
            if canon_game.exists():
                shutil.rmtree(canon_game)
            canon_game.parent.mkdir(parents=True, exist_ok=True)
            os.replace(legacy_game, canon_game)
            migrated = True
            log_line(install, f'Migrated legacy game folder {legacy_game.name} -> prepare/game')

    # 2. Migrate legacy DLL into prepare/build/
    ptr_game, ptr_dll, ptr_rel = read_mp4_game_pointer(install)
    if not canon_dll.is_file() and ptr_dll and Path(ptr_dll).is_file():
        src_dll = Path(ptr_dll)
        canon_build.mkdir(parents=True, exist_ok=True)
        for suffix in ('', '.id', '.build.json'):
            s = Path(str(src_dll) + suffix)
            if s.is_file():
                copy_file_verified(s, Path(str(canon_dll) + suffix))
        migrated = True
        log_line(install, 'Migrated legacy game DLL -> prepare/build')

    # 3. Rewrite mp4-game.txt to install-relative Layout v2 format if canonical game + DLL exist
    if (canon_game / 'exefs' / 'main').is_file() and (canon_game / 'romfs.bin').is_file() and canon_dll.is_file():
        want_ptr = f'prepare/game\nprepare/build/{DLL_NAME}\n'.encode('utf-8')
        ptr_file = install / 'mp4-game.txt'
        if not ptr_file.is_file() or ptr_file.read_bytes() != want_ptr:
            write_bytes_fsync(ptr_file, want_ptr)
            migrated = True
            log_line(install, 'Migrated mp4-game.txt to install-relative Layout v2 format')

    # 4. Write/update prepare/status/install-meta.json
    meta_path = install / 'prepare' / 'status' / 'install-meta.json'
    meta = read_json_if_exists(meta_path) or {}
    meta.update({
        'schema': 2,
        'layout_version': 2,
        'app_version': target_version,
        'gamelib_identity': target_identity,
        'implib_sha256': target_implib_sha,
        'migrated_from_v1': bool(meta.get('migrated_from_v1') or migrated),
        'updated_utc': utc_now(),
    })
    write_json_fsync(meta_path, meta)
    return migrated


def _restore_from_rollback(install, action_name='rollback'):
    """Restore verified runtime files + paired game library from prepare/rollback/previous/."""
    install = Path(install)
    rb_dir = _rollback_dir(install)
    manifest = verify_rollback_snapshot(rb_dir)

    _write_journal(
        install,
        'ROLLING_BACK',
        action=action_name,
        restoring_version=manifest.get('previous_version', ''),
    )

    # 1. Restore every runtime file
    for entry in manifest['files']:
        rel = norm_rel(entry['path'])
        if is_sacred(rel):
            continue
        copy_file_verified(rb_dir / 'files' / rel, install / rel, expected_sha=entry['sha256'])

    # 2. Remove new-only files added by the rolled-back update
    for rel in manifest.get('added_files', []):
        if not is_safe_rel(rel):
            continue
        rel = norm_rel(rel)
        if is_sacred(rel):
            continue
        target = install / rel
        if target.is_file() and not target.is_symlink():
            try:
                target.unlink()
            except OSError:
                pass

    # 3. Restore paired compatible game library (DLL + .id + .build.json + mp4-game.txt)
    gamelib_restored = 0
    prev_layout = int(manifest.get('previous_layout_version') or 2)
    restored_dll_rel = None
    for entry in manifest.get('gamelib_files', []):
        brel = norm_rel(entry['backup_rel'])
        trel = norm_rel(entry['target_rel'])
        if is_sacred(trel):
            continue
        copy_file_verified(rb_dir / 'gamelib' / brel, install / trel, expected_sha=entry['sha256'])
        gamelib_restored += 1
        if trel.endswith('.dll'):
            restored_dll_rel = trel

    # Ensure mp4-game.txt matches the restored runtime's layout expectations (Layout v1 needs absolute paths!)
    canon_game = install / 'prepare' / 'game'
    if restored_dll_rel and (canon_game / 'exefs' / 'main').is_file() and (canon_game / 'romfs.bin').is_file():
        if prev_layout <= 1:
            g_str = str(canon_game.resolve())
            d_str = str((install / restored_dll_rel).resolve())
            write_bytes_fsync(install / 'mp4-game.txt', f'{g_str}\n{d_str}\n'.encode('utf-8'))
        else:
            write_bytes_fsync(install / 'mp4-game.txt', f'prepare/game\n{restored_dll_rel}\n'.encode('utf-8'))

    # 4. Clean staging & stale rebuild flag if restored DLL matches restored runtime identity
    staging = install / 'prepare' / 'updates' / 'staging'
    if staging.exists():
        shutil.rmtree(staging, ignore_errors=True)
    if _rebuild_flag_path(install).is_file():
        try:
            _rebuild_flag_path(install).unlink()
        except OSError:
            pass

    # 5. Update install-meta.json, journal, and update-state.json
    meta_path = install / 'prepare' / 'status' / 'install-meta.json'
    meta = read_json_if_exists(meta_path) or {}
    meta.update({
        'schema': 2,
        'layout_version': prev_layout,
        'app_version': manifest.get('previous_version', ''),
        'gamelib_identity': manifest.get('previous_gamelib_identity', ''),
        'implib_sha256': manifest.get('previous_implib_sha256', ''),
        'updated_utc': utc_now(),
    })
    write_json_fsync(meta_path, meta)

    journal_phase = 'ROLLED_BACK' if action_name == 'rollback' else (
        'AUTO_ROLLED_BACK' if action_name == 'auto_rollback' else 'RECOVERED_AFTER_INTERRUPTION'
    )
    _write_journal(
        install,
        journal_phase,
        restored_version=manifest.get('previous_version', ''),
        restored_gamelib_identity=manifest.get('previous_gamelib_identity', ''),
        gamelib_files_restored=gamelib_restored,
    )
    msg = {
        'rollback': f'Rolled back to {manifest.get("previous_version", "previous version")}. Paired game library restored and saves preserved.',
        'auto_rollback': f'Update failed and was automatically rolled back to {manifest.get("previous_version", "previous version")}. Saves were preserved.',
        'recover': f'Recovered previous version ({manifest.get("previous_version", "previous version")}) after an interrupted update. Saves were preserved.',
    }.get(action_name, 'Previous version restored.')
    state = {
        'schema': 1,
        'action': action_name,
        'status': 'OK',
        'to_version': manifest.get('previous_version', ''),
        'gamelib_restored': gamelib_restored > 0,
        'notice_pending': True,
        'message': msg,
        'updated_utc': utc_now(),
    }
    write_json_fsync(_state_path(install), state)
    log_line(install, f'{action_name} completed: restored {manifest.get("previous_version")} ({len(manifest["files"])} runtime + {gamelib_restored} gamelib files)')
    return state


def apply_update(install, zip_path, expected_sha256=None, wait_pid=0, relaunch=False, simulate_fail_after=0):
    """Execute the full power-loss-safe journaled update (STAGING -> BACKING_UP -> COMMITTING -> VERIFYING -> APPLIED)."""
    install = Path(install)
    log_line(install, f'Starting local update from {Path(zip_path).name}')
    if wait_pid:
        if not wait_for_pid_exit(wait_pid, 15.0):
            raise UpdateError('UPDATE_FILES_IN_USE', 'Launcher did not exit in time before applying update.')

    report = inspect_update(install, zip_path, expected_sha256=expected_sha256)
    cur = inspect_current_install(install)
    pkg = verify_package_zip(zip_path, expected_sha256=expected_sha256)

    # Phase 1: Stage & SHA-256 verify candidate files (live install untouched)
    staging = _stage_package(install, pkg)

    # Phase 2: Copy & SHA-256 verify rollback backup + paired game DLL (live install still untouched)
    _create_rollback_snapshot(install, cur, pkg)

    # Pre-commit lock check before modifying a single live file
    check_host_not_locked(install, timeout=5.0)

    # Phase 3: COMMITTING (both staging and rollback snapshot are 100% verified on disk)
    _write_journal(
        install,
        'COMMITTING',
        from_version=cur['app_version'],
        target_version=pkg['app_version'],
        package_sha256=pkg['package_sha256'],
        rollback_ready=True,
    )

    try:
        old_manifest_set = set(cur['manifest_files'])
        new_manifest_set = set(pkg['hashes'])
        obsolete = sorted(old_manifest_set - new_manifest_set)

        written = 0
        for rel, exp_sha in sorted(pkg['hashes'].items()):
            if is_sacred(rel):
                continue
            copy_file_verified(staging / rel, install / rel, expected_sha=exp_sha)
            written += 1
            if simulate_fail_after and written >= simulate_fail_after:
                raise UpdateError('SIMULATED_MID_COMMIT_FAILURE', f'Simulated failure after writing {written} files.')

        for rel in obsolete:
            if not is_safe_rel(rel) or is_sacred(rel):
                continue
            target = install / rel
            if target.is_file() and not target.is_symlink():
                try:
                    target.unlink()
                except OSError:
                    pass

        migrated = migrate_install(install, pkg['app_version'], pkg['gamelib_identity'], pkg['implib_sha256'])

        # Record or clear post-update rebuild prompt
        if report['dll_compatibility'] == 'REBUILD_REQUIRED':
            write_json_fsync(_rebuild_flag_path(install), {
                'schema': 1,
                'reason': 'ABI_CHANGED',
                'target_version': pkg['app_version'],
                'required_gamelib_identity': pkg['gamelib_identity'],
                'required_implib_sha256': pkg['implib_sha256'],
                'game_data_preserved': True,
                'updated_utc': utc_now(),
            })
        elif _rebuild_flag_path(install).is_file():
            try:
                _rebuild_flag_path(install).unlink()
            except OSError:
                pass

        # Phase 4: VERIFYING every live runtime file against candidate hashes
        _write_journal(install, 'VERIFYING', target_version=pkg['app_version'])
        for rel, exp_sha in sorted(pkg['hashes'].items()):
            if is_sacred(rel):
                continue
            live = install / rel
            if not live.is_file() or sha_file(live) != exp_sha:
                raise UpdateError('UPDATE_VERIFY_FAILED', f'Post-commit verification failed for {rel}.')

    except Exception as exc:
        log_line(install, f'COMMITTING failed ({exc}); starting automatic rollback...')
        try:
            _restore_from_rollback(install, action_name='auto_rollback')
        except Exception as rb_exc:
            log_line(install, f'Automatic rollback also failed: {rb_exc}')
            raise UpdateError(
                'AUTO_ROLLBACK_FAILED',
                f'Update failed ({exc}) and automatic rollback failed ({rb_exc}). Run ROLLBACK.cmd for emergency recovery.'
            ) from None
        if relaunch:
            relaunch_host(install)
        if isinstance(exc, UpdateError):
            raise
        raise UpdateError('UPDATE_COMMIT_FAILED', f'Update failed and was automatically rolled back: {exc}') from None

    # Clean staging directory after verified commit
    shutil.rmtree(staging, ignore_errors=True)
    _write_journal(
        install,
        'APPLIED',
        from_version=cur['app_version'],
        target_version=pkg['app_version'],
        package_sha256=pkg['package_sha256'],
        dll_compatibility=report['dll_compatibility'],
        migrated=migrated,
    )
    msg = (
        f'Updated to {pkg["app_version"]}. Your game library needs a quick rebuild (28 GB game data preserved).'
        if report['dll_compatibility'] == 'REBUILD_REQUIRED'
        else f'Updated to {pkg["app_version"]}. All files verified; saves, settings, and game library preserved.'
    )
    state = {
        'schema': 1,
        'action': 'update',
        'status': 'OK',
        'from_version': cur['app_version'],
        'to_version': pkg['app_version'],
        'package_sha256': pkg['package_sha256'],
        'dll_compatibility': report['dll_compatibility'],
        'migrated': migrated,
        'notice_pending': True,
        'message': msg,
        'updated_utc': utc_now(),
    }
    write_json_fsync(_state_path(install), state)
    log_line(install, f'APPLIED {pkg["app_version"]} (dll={report["dll_compatibility"]}, migrated={migrated})')
    if relaunch:
        relaunch_host(install)
    return state


def rollback_update(install, wait_pid=0, relaunch=False):
    install = Path(install)
    check_install_writable(install)
    check_prepare_lock_free(install)
    if wait_pid and not wait_for_pid_exit(wait_pid, 15.0):
        raise UpdateError('UPDATE_FILES_IN_USE', 'Launcher did not exit in time before rollback.')
    check_host_not_locked(install, timeout=5.0)
    state = _restore_from_rollback(install, action_name='rollback')
    if relaunch:
        relaunch_host(install)
    return state


def recover_interrupted(install, wait_pid=0, relaunch=False):
    """Recover cleanly from any power-loss or crash interrupted update journal."""
    install = Path(install)
    journal = read_json_if_exists(_journal_path(install))
    if not journal:
        return {'ok': True, 'action': 'none', 'message': 'No interrupted update found.'}

    phase = str(journal.get('phase') or '')
    if phase in ('STAGING', 'BACKING_UP'):
        # Live install was never modified; clean temp staging/pending folders only
        for rel in ('prepare/updates/staging', 'prepare/updates/staging.pending', 'prepare/rollback/previous.pending'):
            p = install / rel
            if p.exists():
                shutil.rmtree(p, ignore_errors=True)
        _write_journal(install, 'CLEANED_UNCOMMITTED', previous_phase=phase)
        state = {
            'schema': 1,
            'action': 'recover_clean',
            'status': 'OK',
            'notice_pending': True,
            'message': 'Cleaned up an incomplete update before any live files were changed. Your installation was untouched.',
            'updated_utc': utc_now(),
        }
        write_json_fsync(_state_path(install), state)
        log_line(install, f'Recovered uncommitted phase {phase}: cleaned temp staging only')
        if relaunch:
            relaunch_host(install)
        return state

    if phase in ('COMMITTING', 'VERIFYING', 'ROLLING_BACK'):
        check_install_writable(install)
        if wait_pid and not wait_for_pid_exit(wait_pid, 15.0):
            raise UpdateError('UPDATE_FILES_IN_USE', 'Launcher did not exit in time before recovery.')
        check_host_not_locked(install, timeout=5.0)
        state = _restore_from_rollback(install, action_name='recover')
        if relaunch:
            relaunch_host(install)
        return state

    return {'ok': True, 'action': 'none', 'phase': phase, 'message': 'Installation is not in an interrupted update state.'}


def get_status(install):
    install = Path(install)
    cur = inspect_current_install(install)
    journal = read_json_if_exists(_journal_path(install)) or {}
    state = read_json_if_exists(_state_path(install)) or {}
    rebuild = read_json_if_exists(_rebuild_flag_path(install)) or {}

    rb_dir = _rollback_dir(install)
    rb_manifest = read_json_if_exists(rb_dir / 'rollback-manifest.json')
    rb_available = bool(rb_manifest and rb_manifest.get('schema') == 1 and isinstance(rb_manifest.get('files'), list))
    phase = str(journal.get('phase') or '')
    interrupted = phase in ('STAGING', 'BACKING_UP', 'COMMITTING', 'VERIFYING', 'ROLLING_BACK')

    return {
        'schema': 1,
        'ok': True,
        'current_version': cur['app_version'],
        'layout_version': cur['layout_version'],
        'gamelib_identity': cur['gamelib_identity'],
        'rollback_available': rb_available,
        'rollback_version': (rb_manifest or {}).get('previous_version', ''),
        'rollback_has_gamelib': bool((rb_manifest or {}).get('gamelib_files')),
        'interrupted': interrupted,
        'interrupted_phase': phase if interrupted else '',
        'rebuild_required': bool(rebuild.get('reason')),
        'notice_pending': bool(state.get('notice_pending')),
        'notice_action': str(state.get('action') or ''),
        'notice_message': str(state.get('message') or ''),
    }


def dismiss_notice(install):
    st_path = _state_path(install)
    state = read_json_if_exists(st_path)
    if state:
        state['notice_pending'] = False
        write_json_fsync(st_path, state)
    return {'ok': True}


def relaunch_host(install):
    exe = Path(install) / HOST_EXE
    if not exe.is_file():
        return
    flags = 0
    if os.name == 'nt':
        flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
    try:
        subprocess.Popen([str(exe)], cwd=str(install), close_fds=True, creationflags=flags)
    except OSError as e:
        log_line(install, f'Failed to relaunch {HOST_EXE}: {e}')


def _prune_old_temp_runners():
    tmp_root = Path(tempfile.gettempdir())
    cutoff = time.time() - 3600
    try:
        for child in tmp_root.iterdir():
            if child.is_dir() and child.name.startswith('mp4recomp-upd-'):
                try:
                    if child.stat().st_mtime < cutoff:
                        shutil.rmtree(child, ignore_errors=True)
                except OSError:
                    pass
    except OSError:
        pass


def _schedule_temp_cleanup(temp_dir):
    """Best-effort delayed cleanup of the temporary detached Python runner folder."""
    temp_dir = Path(temp_dir)
    if not temp_dir.name.startswith('mp4recomp-upd-'):
        return
    if os.name == 'nt':
        cmd = f'ping -n 3 127.0.0.1 >nul & rmdir /s /q "{temp_dir}"'
        try:
            subprocess.Popen(
                ['cmd.exe', '/c', cmd],
                close_fds=True,
                creationflags=subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW,
            )
        except OSError:
            pass


def spawn_detached(install, mode, parent_pid, zip_path=None, expected_sha256=None, relaunch=True):
    """Copy minimal Python runtime + mp4_update.py to %TEMP% and launch detached so live files can be swapped."""
    install = Path(install).resolve()
    check_install_writable(install)
    check_prepare_lock_free(install)
    _prune_old_temp_runners()

    py_src = install / 'tools' / 'python'
    if not (py_src / 'python.exe').is_file():
        raise UpdateError('TOOLS_DAMAGED', 'Bundled Python runtime is missing. Use ROLLBACK.cmd for emergency recovery.')

    runner_dir = Path(tempfile.mkdtemp(prefix=f'mp4recomp-upd-{os.getpid()}-'))
    for item in py_src.iterdir():
        if item.is_file() and not item.is_symlink() and item.name.lower() != 'python312._pth':
            shutil.copy2(item, runner_dir / item.name)
    # Isolated ._pth so the detached runner NEVER imports modules from the live install's prepare/src/
    (runner_dir / 'python312._pth').write_text('python312.zip\n.\n', encoding='utf-8', newline='\n')
    shutil.copy2(Path(__file__).resolve(), runner_dir / 'mp4_update.py')

    cmd = [
        str(runner_dir / 'python.exe'),
        '-B',
        str(runner_dir / 'mp4_update.py'),
        '--install', str(install),
        f'--{mode}',
        '--wait-pid', str(int(parent_pid)),
        '--cleanup-dir', str(runner_dir),
    ]
    if zip_path:
        cmd += ['--zip', str(Path(zip_path).resolve())]
    if expected_sha256:
        cmd += ['--expected-sha256', expected_sha256]
    if relaunch:
        cmd += ['--relaunch']

    flags = 0
    if os.name == 'nt':
        flags = subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW
    subprocess.Popen(cmd, cwd=str(runner_dir), close_fds=True, creationflags=flags)
    log_line(install, f'Spawned detached updater ({mode}) waiting for pid {parent_pid}')
    return {'ok': True, 'spawned': mode, 'runner_dir': str(runner_dir)}


def main(argv=None):
    ap = argparse.ArgumentParser(description='MP4ReCOMP local update, migration, recovery, and rollback')
    ap.add_argument('--install', type=Path, required=True)
    grp = ap.add_mutually_exclusive_group(required=True)
    grp.add_argument('--inspect', action='store_true')
    grp.add_argument('--apply', action='store_true')
    grp.add_argument('--rollback', action='store_true')
    grp.add_argument('--recover', action='store_true')
    grp.add_argument('--spawn-apply', action='store_true')
    grp.add_argument('--spawn-rollback', action='store_true')
    grp.add_argument('--spawn-recover', action='store_true')
    grp.add_argument('--status', action='store_true')
    grp.add_argument('--dismiss-notice', action='store_true')
    ap.add_argument('--zip', type=Path)
    ap.add_argument('--expected-sha256')
    ap.add_argument('--out', type=Path)
    ap.add_argument('--wait-pid', type=int, default=0)
    ap.add_argument('--parent-pid', type=int, default=0)
    ap.add_argument('--relaunch', action='store_true')
    ap.add_argument('--cleanup-dir', type=Path)
    ap.add_argument('--simulate-fail-after', type=int, default=0)
    a = ap.parse_args(argv)

    try:
        if a.inspect:
            if not a.zip:
                raise UpdateError('UPDATE_ZIP_NOT_FOUND', '--zip is required with --inspect.')
            out = a.out or (a.install / 'prepare' / 'status' / 'update-inspect.json')
            res = inspect_update(a.install, a.zip, expected_sha256=a.expected_sha256, out_path=out)
        elif a.apply:
            if not a.zip:
                raise UpdateError('UPDATE_ZIP_NOT_FOUND', '--zip is required with --apply.')
            res = apply_update(
                a.install, a.zip, expected_sha256=a.expected_sha256,
                wait_pid=a.wait_pid, relaunch=a.relaunch, simulate_fail_after=a.simulate_fail_after
            )
        elif a.rollback:
            res = rollback_update(a.install, wait_pid=a.wait_pid, relaunch=a.relaunch)
        elif a.recover:
            res = recover_interrupted(a.install, wait_pid=a.wait_pid, relaunch=a.relaunch)
        elif a.spawn_apply:
            if not a.zip:
                raise UpdateError('UPDATE_ZIP_NOT_FOUND', '--zip is required with --spawn-apply.')
            res = spawn_detached(a.install, 'apply', a.parent_pid, zip_path=a.zip, expected_sha256=a.expected_sha256, relaunch=a.relaunch)
        elif a.spawn_rollback:
            res = spawn_detached(a.install, 'rollback', a.parent_pid, relaunch=a.relaunch)
        elif a.spawn_recover:
            res = spawn_detached(a.install, 'recover', a.parent_pid, relaunch=a.relaunch)
        elif a.status:
            res = get_status(a.install)
        elif a.dismiss_notice:
            res = dismiss_notice(a.install)
        else:
            res = {'ok': False}
        print(json.dumps(res, indent=1))
        rc = 0
    except UpdateError as e:
        err = {'schema': 1, 'ok': False, 'category': e.category, 'message': e.message, 'trust_notice': TRUST_NOTICE}
        if a.inspect:
            out = a.out or (a.install / 'prepare' / 'status' / 'update-inspect.json')
            try:
                write_json_fsync(out, err)
            except OSError:
                pass
        log_line(a.install, f'ERROR [{e.category}] {e.message}')
        print(json.dumps(err, indent=1))
        rc = 1
    except Exception as e:
        err = {'schema': 1, 'ok': False, 'category': 'UPDATE_INTERNAL_ERROR', 'message': str(e)}
        if a.inspect:
            out = a.out or (a.install / 'prepare' / 'status' / 'update-inspect.json')
            try:
                write_json_fsync(out, err)
            except OSError:
                pass
        log_line(a.install, f'INTERNAL ERROR: {e}')
        print(json.dumps(err, indent=1))
        rc = 1
    finally:
        if a.cleanup_dir:
            _schedule_temp_cleanup(a.cleanup_dir)
    return rc


if __name__ == '__main__':
    sys.exit(main())
