"""REL-01B / REL-01C / REL-01D / REL-01E-Import: standalone installation staging, preflight, canonical promotion,
repair, rebuild and recovery.

Accepted verified Switch 1 v1.1.0 inputs (one folder):
  1. Base game (.xci / .nsp) + 1.1.0 update (.nsp / .xci) + user-supplied prod.keys (and optional title.keys)
     via the clean-room MIT reader in mp4_container.py (zero embedded keys/seeds, zero external import tools).
  2. Already-decrypted .xci / .nsp base + 1.1.0 update (no keys required).
  3. Pre-extracted folder holding exefs/ (5 files) and romfs.bin (28,167,095,296 bytes).

REL-01D canonical layout inside <install>/prepare/:
  prepare/game/            live verified 1.1.0 exefs/ + romfs.bin + .verified.json
  prepare/build/           live verified lasgame-id1-rt-o1.dll + .id + .build.json
  prepare/work/active/     deterministic resumable staging & verified .o cache
  prepare/work/rebuild/    isolated staging for non-destructive Rebuild (live build stays playable if it fails)
  prepare/status/          prepare-state.json, preflight.json, launcher-status.txt, prepare.log, selected-dll-receipt.json
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time

import mp4_container
from mp4_launcher_pipeline import PipelineError, replace_retrying
from mp4_bundle import sha_file
from mp4_host import HOST_MODULE, implib_path

# Hashes of the already updated files accepted for this build. Fail closed for other layouts.
MODULES = {
    'main': 'c161fc96a95dc2dbe57f802909929c681535ec240077dde2f0f6dae8f8128cf4',
    'subsdk0': '2dc562c38a3a14bfc52de77e7e6b0aa467d3cc96537d4c8eb188f2461d465474',
    'sdk': 'd9603da511445c2094d85a27b49a9338cb5aedab7dbd01a32043ca34b6ba8dc3',
    'rtld': 'ab43bf82195942d88c9fe6378383aa0512ea707f691c22747b875ad0aba655ba',
    'main.npdm': '5b8ae3b1a3cf89b2dd46a75de7fe9886f5ae77582e586a8c3d3c350336a6040f',
}
IMAGE_SIZE = 28167095296
IMAGE_HASH = 'c133b8ddb71e8882e3795b182dff6f5062c32ed6f88c3476593f717a25b55d23'
BUILD_HEADROOM = 8 << 30  # matches mp4_native_opt.py's 8 GiB free-disk guard
DLL_NAME = 'lasgame-id1-rt-o1.dll'


def regular_path(path, error, *, directory=False):
    """Check every component before opening the leaf, including Windows junctions."""
    if not path.is_absolute() or path.drive.startswith('\\\\') or '..' in path.parts:
        raise PipelineError(error)
    current = Path(path.anchor)
    try:
        for part in path.parts[1:]:
            current = current / part
            st = current.lstat()
            if stat.S_ISLNK(st.st_mode) or getattr(st, 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                raise PipelineError(error)
        if not (stat.S_ISDIR if directory else stat.S_ISREG)(current.lstat().st_mode):
            raise PipelineError(error)
    except OSError:
        raise PipelineError(error) from None
    return current


def write_json_atomic(path, payload):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.pending')
    tmp.write_text(json.dumps(payload, indent=2) + '\n', encoding='utf-8', newline='\n')
    try:
        replace_retrying(tmp, path, 1.0)
    except PermissionError:
        path.write_text(json.dumps(payload, indent=2) + '\n', encoding='utf-8', newline='\n')
        try:
            tmp.unlink()
        except OSError:
            pass


def state_path(layout):
    return layout.stage_dir / 'prepare-state.json'


def read_state(layout):
    p = state_path(layout)
    if p.is_symlink() or not p.is_file():
        return {}
    try:
        data = json.loads(p.read_text(encoding='utf-8'))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def write_state(layout, state, *, mode='prepare', stage='SELECTING_FILES', category='NONE',
                input_kind='', game_verified=False):
    payload = {
        'schema': 1,
        'state': state,
        'mode': mode,
        'stage': stage,
        'category': category or 'NONE',
        'input_kind': input_kind,
        'game_verified': bool(game_verified),
        'updated_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
    }
    try:
        write_json_atomic(state_path(layout), payload)
    except OSError:
        pass


def check_writable(layout):
    """Fail immediately with INSTALL_NOT_WRITABLE if the install folder is read-only (e.g. Program Files)."""
    probe_dir = layout.install / 'prepare'
    if not probe_dir.is_dir():
        probe_dir = layout.install
    probe = probe_dir / f'.mp4-write-test-{os.getpid()}.tmp'
    try:
        probe.write_bytes(b'ok')
        probe.unlink()
    except OSError:
        raise PipelineError('INSTALL_NOT_WRITABLE') from None


def toolchain(layout):
    app = layout.install
    tools = app / 'tools'
    python = tools / 'python/python.exe'
    directory = tools / 'llvm/bin'
    cc = directory / 'clang.exe'
    for path in (python, cc, directory / 'ld.lld.exe'):
        regular_path(path, 'TOOLS_DAMAGED')
    if Path(sys.executable) != python or not sys.flags.isolated:
        raise PipelineError('TOOLS_DAMAGED')
    # The interpreter uses python312._pth. No host include/library search paths or compiler overrides.
    system = Path(os.environ['SystemRoot'])
    tmp = layout.stage_dir / 'tmp'
    tmp.mkdir(parents=True, exist_ok=True)
    regular_path(tmp, 'TOOLS_DAMAGED', directory=True)
    os.environ.clear()
    os.environ.update(SystemRoot=str(system), WINDIR=str(system), TEMP=str(tmp), TMP=str(tmp),
                      PATH=os.pathsep.join(map(str, (directory, python.parent, system / 'System32', system))))
    if not (app / 'tool-files.json').is_file():
        raise PipelineError('TOOLS_DAMAGED')
    inventory = json.loads((app / 'tool-files.json').read_text())
    for program in (cc, directory / 'ld.lld.exe', python, python.parent / 'python312._pth'):
        if sha_file(program) != inventory.get(program.relative_to(app).as_posix()):
            raise PipelineError('TOOLS_DAMAGED')
    return cc


def canonical_build_dir(layout):
    return layout.install / 'prepare' / 'build'


def canonical_dll_path(layout):
    return canonical_build_dir(layout) / DLL_NAME


def active_work_dir(layout):
    return layout.work / 'active'


def rebuild_work_dir(layout):
    return layout.work / 'rebuild'


def _has_direct_input(folder):
    if (folder / 'exefs').exists() or (folder / 'romfs.bin').exists():
        return True
    try:
        for p in folder.iterdir():
            if p.is_file() and not p.is_symlink() and p.suffix.lower() in (*mp4_container.PACKAGES, *mp4_container.COMPRESSED):
                return True
    except OSError:
        return False
    return False


def resolve_selected_root(layout, selected):
    """Validate selected folder (no symlinks/junctions, outside install) with single-unambiguous-subfolder fallback."""
    if not selected:
        raise PipelineError('NEED_GAME_FOLDER')
    regular_path(selected, 'NEED_UPDATED_FOLDER', directory=True)
    root = selected.resolve(strict=True)
    inst = layout.install.resolve(strict=True)
    if root == inst or inst in root.parents:
        raise PipelineError('UNSAFE_GAME_FOLDER_LOCATION')
    if not _has_direct_input(root):
        subdirs = [d for d in root.iterdir()
                   if d.is_dir() and not d.is_symlink()
                   and not (getattr(d.lstat(), 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)]
        candidates = [d for d in subdirs if _has_direct_input(d)]
        if len(candidates) == 1:
            sub = candidates[0].resolve(strict=True)
            if sub == inst or inst in sub.parents:
                raise PipelineError('UNSAFE_GAME_FOLDER_LOCATION')
            root = sub
    return root


def find_user_keys(folder):
    """Locate user-supplied prod.keys (and optional title.keys) without copying or logging key contents."""
    prod, title = None, None
    for base in (folder, folder / 'keys'):
        if not base.is_dir() or base.is_symlink():
            continue
        if prod is None:
            for name in ('prod.keys', 'prod.keys.txt'):
                cand = base / name
                if cand.is_file() and not cand.is_symlink():
                    try:
                        prod = regular_path(cand, 'PROD_KEYS_NOT_FOUND')
                        break
                    except PipelineError:
                        continue
        if title is None:
            for name in ('title.keys', 'title.keys.txt'):
                cand = base / name
                if cand.is_file() and not cand.is_symlink():
                    try:
                        title = regular_path(cand, 'PROD_KEYS_NOT_FOUND')
                        break
                    except PipelineError:
                        continue
    return prod, title


def verify_staged_game(game_dir, *, full_romfs_hash=False):
    """Check whether game_dir holds the verified 1.1.0 exefs/ + romfs.bin.
    When full_romfs_hash is False, uses the verified marker + exact size + mtime_ns for fast checks; when True, hashes
    all 28.2 GB of romfs.bin as well."""
    try:
        regular_path(game_dir, 'GAME_DATA_DAMAGED', directory=True)
        exefs = regular_path(game_dir / 'exefs', 'GAME_DATA_DAMAGED', directory=True)
        image = regular_path(game_dir / 'romfs.bin', 'GAME_DATA_DAMAGED')
    except PipelineError:
        return False
    try:
        if {p.name for p in exefs.iterdir()} != set(MODULES):
            return False
        st = image.stat()
        if st.st_size != IMAGE_SIZE:
            return False
        for name, expected in MODULES.items():
            mod = regular_path(exefs / name, 'GAME_DATA_DAMAGED')
            if mod.stat().st_size > 32 << 20 or sha_file(mod) != expected:
                return False
        marker = game_dir / '.verified.json'
        if not full_romfs_hash and marker.is_file() and not marker.is_symlink():
            meta = json.loads(marker.read_text(encoding='utf-8'))
            if (meta.get('romfs_sha256') == IMAGE_HASH
                    and meta.get('romfs_size') == IMAGE_SIZE
                    and meta.get('romfs_mtime_ns') == st.st_mtime_ns):
                return True
        if sha_file(image) != IMAGE_HASH:
            return False
        write_verified_marker(game_dir)
        return True
    except (OSError, ValueError, PipelineError):
        return False


def write_verified_marker(game_dir):
    image = game_dir / 'romfs.bin'
    st = image.stat()
    write_json_atomic(game_dir / '.verified.json', {
        'schema': 1,
        'romfs_size': IMAGE_SIZE,
        'romfs_sha256': IMAGE_HASH,
        'romfs_mtime_ns': st.st_mtime_ns,
        'exefs': MODULES,
    })


def sync_update_exefs(game_dir, work_dir):
    """Ensure work_dir/update holds the 5 verified ExeFS modules for mp4_full_lift.py."""
    upd = work_dir / 'update'
    upd.mkdir(parents=True, exist_ok=True)
    for name, expected in MODULES.items():
        dst = upd / name
        if dst.is_file() and not dst.is_symlink() and sha_file(dst) == expected:
            continue
        shutil.copyfile(game_dir / 'exefs' / name, dst)
        if sha_file(dst) != expected:
            raise PipelineError('GAME_DATA_DAMAGED')


def canonical_game_dir(layout):
    g = getattr(layout, 'game', None)
    return g if isinstance(g, Path) else (layout.install / 'prepare' / 'game')


def adopt_legacy_game(layout):
    """Migrate a valid REL-01C prepare/work/fresh-*/game into canonical prepare/game/ without copying 28 GB."""
    target_game = canonical_game_dir(layout)
    if verify_staged_game(target_game, full_romfs_hash=False):
        return True
    if not layout.work.is_dir():
        return False
    candidates = sorted(
        (p for p in layout.work.glob('fresh-*') if p.is_dir() and not p.is_symlink() and (p / 'game').is_dir()),
        key=lambda p: p.stat().st_mtime, reverse=True,
    )
    for cand in candidates:
        cand_game = cand / 'game'
        if verify_staged_game(cand_game, full_romfs_hash=False):
            promote_staged_game(layout, cand_game)
            return True
    return False


def promote_staged_game(layout, staged_game):
    """Promote verified staged_game into canonical prepare/game/ atomically (same-volume rename)."""
    target = canonical_game_dir(layout)
    target.parent.mkdir(parents=True, exist_ok=True)
    if staged_game.resolve() == target.resolve():
        return target
    backup = None
    if target.exists():
        backup = layout.work / f'.old-game-{os.getpid()}'
        if backup.exists():
            shutil.rmtree(backup, ignore_errors=True)
        os.replace(target, backup)
    try:
        os.replace(staged_game, target)
    except OSError:
        if backup is not None and backup.exists() and not target.exists():
            try:
                os.replace(backup, target)
            except OSError:
                pass
        raise PipelineError('INTERNAL_IO_ERROR') from None
    if backup is not None and backup.exists():
        shutil.rmtree(backup, ignore_errors=True)
    return target


def promote_dll(src_dll, layout):
    """Promote validated game DLL + .id + .build.json into canonical prepare/build/ without breaking an in-use DLL."""
    src_dll = Path(src_dll)
    build_dir = canonical_build_dir(layout)
    build_dir.mkdir(parents=True, exist_ok=True)
    regular_path(build_dir, 'PREPARE_FILES_DAMAGED', directory=True)
    dst_dll = build_dir / src_dll.name
    pairs = [
        (src_dll, dst_dll),
        (Path(str(src_dll) + '.id'), Path(str(dst_dll) + '.id')),
        (Path(str(src_dll) + '.build.json'), Path(str(dst_dll) + '.build.json')),
    ]
    staged = []
    try:
        for src, dst in pairs:
            pending = dst.with_name(dst.name + '.pending')
            shutil.copyfile(src, pending)
            staged.append((pending, dst))
        for pending, dst in staged:
            try:
                replace_retrying(pending, dst, 1.0)
            except PermissionError:
                raise PipelineError('DLL_IN_USE') from None
    except Exception:
        for pending, _ in staged:
            try:
                pending.unlink()
            except OSError:
                pass
        raise
    rebuild_flag = layout.stage_dir / 'post-update-rebuild.json'
    if rebuild_flag.is_file() and not rebuild_flag.is_symlink():
        try:
            rebuild_flag.unlink()
        except OSError:
            pass
    return dst_dll


def cleanup_stale_work(layout, *, keep_active=True):
    """Remove abandoned legacy fresh-* folders, rebuild staging, and temporary leftovers; never touch live game/build."""
    if not layout.work.is_dir():
        return
    for entry in list(layout.work.iterdir()):
        if entry.is_symlink():
            continue
        name = entry.name
        if keep_active and name == 'active':
            # Remove any leftover staged game/ inside active once canonical prepare/game/ is live
            leftover_game = entry / 'game'
            if leftover_game.is_dir() and layout.game.is_dir():
                shutil.rmtree(leftover_game, ignore_errors=True)
            continue
        if name.startswith(('fresh-', 'rebuild', '.old-game-')) or (not keep_active and name == 'active'):
            shutil.rmtree(entry, ignore_errors=True)


def discard_staging(layout):
    """Discard incomplete preparation staging and reset state without touching any ready installation, saves or caches."""
    cleanup_stale_work(layout, keep_active=False)
    st = state_path(layout)
    if st.is_file() and not st.is_symlink():
        try:
            st.unlink()
        except OSError:
            pass


def inspect_selection(layout, selected):
    """Fast, read-only inspection of a selected game folder. Returns dict with kind, root, found, keys, title_keys."""
    root = resolve_selected_root(layout, selected)
    if not (root / 'exefs').exists() and not (root / 'romfs.bin').exists() and (found := mp4_container.package_files(root)):
        files = []
        used_keys = False
        prod_keys, title_keys = None, None
        try:
            for path in found:
                files.append(regular_path(path, 'PACKAGE_DAMAGED').open('rb'))
            try:
                source = mp4_container.open_game(files, keys=None)
            except PipelineError as e:
                if str(e) != 'INPUT_ENCRYPTED':
                    raise
                prod_keys, title_keys = find_user_keys(root)
                if prod_keys is None:
                    raise PipelineError('PROD_KEYS_NOT_FOUND') from None
                keyset = mp4_container.KeySet.from_files(prod_keys, title_keys)
                source = mp4_container.open_game(files, keys=keyset)
                used_keys = True
            if set(source.exefs) != set(MODULES) or source.size != IMAGE_SIZE:
                raise PipelineError('WRONG_GAME_VERSION')
            for name, expected in MODULES.items():
                if source.exefs[name].size > 32 << 20:
                    raise PipelineError('WRONG_GAME_VERSION')
                data = source.exefs[name].read(0, source.exefs[name].size)
                if hashlib.sha256(data).hexdigest() != expected:
                    raise PipelineError('WRONG_GAME_VERSION')
            return {
                'kind': 'packages_encrypted' if used_keys else 'packages_decrypted',
                'root': root,
                'found': found,
                'keys': prod_keys,
                'title_keys': title_keys,
            }
        finally:
            for f in files:
                f.close()
    exefs = regular_path(root / 'exefs', 'NEED_UPDATED_FOLDER', directory=True)
    image = regular_path(root / 'romfs.bin', 'NEED_UPDATED_FOLDER')
    if {p.name for p in exefs.iterdir()} != set(MODULES) or image.stat().st_size != IMAGE_SIZE:
        raise PipelineError('INPUT_MISMATCH')
    for name, expected in MODULES.items():
        module = regular_path(exefs / name, 'INPUT_MISMATCH')
        if module.stat().st_size > 32 << 20 or sha_file(module) != expected:
            raise PipelineError('INPUT_MISMATCH')
    return {'kind': 'extracted', 'root': root, 'found': [], 'keys': None, 'title_keys': None}


def check_free_space(layout, *, need_game_copy):
    free = shutil.disk_usage(layout.install).free
    need = (IMAGE_SIZE + BUILD_HEADROOM) if need_game_copy else BUILD_HEADROOM
    # If an active staging copy of romfs.bin is already partially/fully written, account for it so resume doesn't false-fail
    if need_game_copy:
        part = active_work_dir(layout) / 'game' / 'romfs.bin'
        if part.is_file() and not part.is_symlink():
            try:
                need = max(BUILD_HEADROOM, need - part.stat().st_size)
            except OSError:
                pass
    if free < need:
        raise PipelineError('LOW_SPACE')
    return free, need


def preflight(layout, selected, *, want_id, validate_dll_fn):
    """Read-only selection & installation health preflight; writes sanitized prepare/status/preflight.json."""
    result = {
        'schema': 1,
        'ok': False,
        'category': 'NONE',
        'input_kind': '',
        'has_staged_game': False,
        'has_valid_dll': False,
        'has_resumable_work': False,
        'free_gb': 0.0,
        'need_gb': 0.0,
    }
    try:
        check_writable(layout)
        has_game = verify_staged_game(layout.game, full_romfs_hash=False)
        if not has_game and layout.work.is_dir():
            for cand in layout.work.glob('fresh-*'):
                if cand.is_dir() and not cand.is_symlink() and verify_staged_game(cand / 'game', full_romfs_hash=False):
                    has_game = True
                    break
        dll = canonical_dll_path(layout)
        has_dll = dll.is_file() and validate_dll_fn(dll, want_id) is not None
        st = read_state(layout)
        has_resume = (
            st.get('state') in ('RUNNING', 'CANCELLED', 'BLOCKED')
            and (active_work_dir(layout).is_dir() or has_game)
            and not has_dll
        )
        result['has_staged_game'] = has_game
        result['has_valid_dll'] = has_dll
        result['has_resumable_work'] = has_resume

        need_copy = not has_game
        if selected:
            info = inspect_selection(layout, selected)
            result['input_kind'] = info['kind']
            need_copy = True if not has_game else False
        elif has_game:
            result['input_kind'] = 'staged_local'
        else:
            raise PipelineError('NEED_GAME_FOLDER')

        free, need = check_free_space(layout, need_game_copy=need_copy)
        result['free_gb'] = round(free / (1 << 30), 1)
        result['need_gb'] = round(need / (1 << 30), 1)
        result['ok'] = True
        result['category'] = 'READY_TO_PREPARE'
    except PipelineError as e:
        result['ok'] = False
        result['category'] = str(e)
        try:
            free = shutil.disk_usage(layout.install).free
            result['free_gb'] = round(free / (1 << 30), 1)
            need = (IMAGE_SIZE + BUILD_HEADROOM) if not result['has_staged_game'] else BUILD_HEADROOM
            result['need_gb'] = round(need / (1 << 30), 1)
        except OSError:
            pass
    try:
        write_json_atomic(layout.stage_dir / 'preflight.json', result)
    except OSError:
        pass
    return result


def prepare_active_work(layout):
    layout.work.mkdir(parents=True, exist_ok=True)
    regular_path(layout.work, 'UNSAFE_GAME_FOLDER_LOCATION', directory=True)
    work = active_work_dir(layout)
    work.mkdir(exist_ok=True)
    regular_path(work, 'UNSAFE_GAME_FOLDER_LOCATION', directory=True)
    (work / 'update').mkdir(exist_ok=True)
    return work


def stage_with_kind(layout, selected, status, *, mode='prepare'):
    """Stage or reuse verified Switch 1 v1.1.0 game data into canonical prepare/game/ and return (work_dir, game_dir, input_kind).
    Refuses invalid/encrypted/missing inputs BEFORE creating prepare/work/ or writing any bytes."""
    check_writable(layout)
    target_game = canonical_game_dir(layout)

    # 1. Adopt legacy REL-01C fresh-*/game if canonical prepare/game/ is absent (read-only if work/ doesn't exist)
    adopt_legacy_game(layout)

    # 2. Check whether canonical prepare/game/ is already verified (or resumable from active/game/)
    if not verify_staged_game(target_game, full_romfs_hash=False):
        staged_resume = active_work_dir(layout) / 'game'
        if staged_resume.is_dir() and verify_staged_game(staged_resume, full_romfs_hash=False):
            promote_staged_game(layout, staged_resume)

    full_verify_existing = (mode == 'repair')
    existing_ok = verify_staged_game(target_game, full_romfs_hash=full_verify_existing)

    # Repair & Rebuild reuse verified local prepare/game/ without re-copying 28 GB
    if existing_ok and (mode in ('repair', 'rebuild') or not selected):
        check_free_space(layout, need_game_copy=False)
        work = prepare_active_work(layout)
        sync_update_exefs(target_game, work)
        return work, target_game, 'staged_local'

    # If existing game is already valid during normal prepare AND user explicitly picked a folder, validate the source
    # thoroughly (including romfs.bin hash for extracted folders) so a damaged newly-picked folder is never silently ignored.
    if existing_ok and selected:
        info = inspect_selection(layout, selected)
        if info['kind'] == 'extracted':
            if sha_file(regular_path(info['root'] / 'romfs.bin', 'INPUT_MISMATCH')) != IMAGE_HASH:
                raise PipelineError('INPUT_MISMATCH')
        check_free_space(layout, need_game_copy=False)
        work = prepare_active_work(layout)
        sync_update_exefs(target_game, work)
        return work, target_game, info['kind']

    # No verified local game data yet (or damaged during repair): validate selection & space BEFORE creating work/
    if not selected:
        raise PipelineError('GAME_DATA_DAMAGED' if mode == 'repair' else 'NEED_GAME_FOLDER')

    info = inspect_selection(layout, selected)
    check_free_space(layout, need_game_copy=True)
    work = prepare_active_work(layout)
    staged_game = work / 'game'
    if staged_game.exists():
        shutil.rmtree(staged_game, ignore_errors=True)
    (staged_game / 'exefs').mkdir(parents=True)

    kind = info['kind']
    if kind == 'extracted':
        root = info['root']
        exefs = regular_path(root / 'exefs', 'NEED_UPDATED_FOLDER', directory=True)
        image = regular_path(root / 'romfs.bin', 'NEED_UPDATED_FOLDER')
        for name, expected in MODULES.items():
            dest = staged_game / 'exefs' / name
            shutil.copyfile(exefs / name, dest)
            if sha_file(dest) != expected:
                raise PipelineError('INPUT_MISMATCH')
        with image.open('rb') as src:
            write_image(staged_game / 'romfs.bin', iter(lambda: src.read(8 << 20), b''), status)
    elif kind in ('packages_decrypted', 'packages_encrypted'):
        stage_packages(info['found'], staged_game, status, prod_keys=info['keys'], title_keys=info.get('title_keys'))
    else:
        raise PipelineError('NEED_UPDATED_FOLDER')

    write_verified_marker(staged_game)
    promote_staged_game(layout, staged_game)
    sync_update_exefs(target_game, work)
    return work, target_game, kind


def stage(layout, selected, status, *, mode='prepare'):
    """Backwards-compatible 2-tuple wrapper returning (work_dir, game_dir)."""
    work, game, _ = stage_with_kind(layout, selected, status, mode=mode)
    return work, game


def stage_packages(found, staged_game, status, *, prod_keys=None, title_keys=None):
    """Stage ExeFS and patched RomFS from .xci / .nsp packages (plaintext or decrypted in memory with user keys)."""
    files = []
    try:
        for path in found:
            files.append(regular_path(path, 'PACKAGE_DAMAGED').open('rb'))
        keyset = mp4_container.KeySet.from_files(prod_keys, title_keys) if prod_keys is not None else None
        source = mp4_container.open_game(files, keys=keyset)
        if set(source.exefs) != set(MODULES) or source.size != IMAGE_SIZE:
            raise PipelineError('WRONG_GAME_VERSION')
        for name, expected in MODULES.items():
            if source.exefs[name].size > 32 << 20:
                raise PipelineError('WRONG_GAME_VERSION')
            data = source.exefs[name].read(0, source.exefs[name].size)
            if hashlib.sha256(data).hexdigest() != expected:
                raise PipelineError('WRONG_GAME_VERSION')
            (staged_game / 'exefs' / name).write_bytes(data)
        write_image(staged_game / 'romfs.bin', source.blocks(), status)
    finally:
        for f in files:
            f.close()


def write_image(target, blocks, status):
    status('IMPORTING_ROMFS', done=0, total=1000)
    digest = hashlib.sha256()
    done = last = 0
    with target.open('xb') as dst:
        for block in blocks:
            done += len(block)
            if done > IMAGE_SIZE:
                raise PipelineError('INPUT_MISMATCH')
            digest.update(block)
            dst.write(block)
            progress = done * 1000 // IMAGE_SIZE
            if progress >= last + 5:
                status('IMPORTING_ROMFS', done=progress, total=1000)
                last = progress
    if done != IMAGE_SIZE or digest.hexdigest() != IMAGE_HASH:
        raise PipelineError('INPUT_MISMATCH')


def validate_host(layout, sidecar, manifest):
    exe = layout.install / HOST_MODULE
    if (manifest.get('standalone') != 1 or sha_file(exe) != sidecar.get('exe_sha256')
            or manifest['program_identity'] != sidecar.get('identity')
            or sha_file(implib_path(layout.source)) != manifest['files'][implib_path(layout.source).relative_to(layout.source).as_posix()]):
        raise PipelineError('PREPARE_FILES_DAMAGED')
