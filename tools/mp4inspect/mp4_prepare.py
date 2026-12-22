#!/usr/bin/env python3
"""MP4-UI-02: the launcher's Prepare - get this PC ready to play, reusing whatever is already done.

  1 SELECTING_FILES   find the private work folder (ExeFS modules, generated C, the game DLL) and the game data
  2 EXTRACTING_EXEFS  only when no work folder exists: the ExeFS modules from the chosen XCI / NSP (mp4exefs.exe)
  3 IMPORTING_ROMFS   only when local-private\\claude-game has no 1.1.0 exefs\\ + romfs.bin: zaimport --title
  4 GENERATING_CODE   only when no generated C exists (mp4_full_lift.py)
    COMPILING_NATIVE  only when no game DLL exists (mp4_native_compile.py, then mp4_native_abi.py: LINKING_ABI)
  5 READY             writes the launcher's pointer file: line 1 the game folder, line 2 the game DLL

The status file keeps the four-line protocol of MP4-04E (stage=, category=, units_done=, units_total=): ASCII, no paths.
Private tool output goes to *.private.log files under local-private (never into the status file).
Nothing here deletes or overwrites game files; a step that is already done is skipped.

Two layouts (CODE-AUDIT-01E, AUD01-002B): --workspace <dev folder> (source/, preview/, local-private/, stage/: as
before) or --install <program folder> (an installation made by mp4_make_install.py: everything under prepare/,
mp4_bundle.py). The install layout never looks into a dev workspace.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def _early_status_dir():
    """Run 206: the launcher shows only the status file. Before anything can fail, send Python's own errors (an import
    error, a traceback) to prepare-helper.log next to it, and report a stop the launcher can show."""
    if '--status' in sys.argv[1:-1]:
        return Path(sys.argv[sys.argv.index('--status') + 1]).parent
    return None


def _early_blocked(category):
    if _early_status_dir() is None:
        return
    try:
        p = Path(sys.argv[sys.argv.index('--status') + 1])
        tmp = p.with_suffix('.pending')
        tmp.write_text(f'stage=BLOCKED\ncategory={category}\nunits_done=0\nunits_total=0\n', encoding='ascii', newline='\n')
        for _ in range(100):  # (the launcher may be reading it: Windows then refuses the replace for a moment)
            try:
                os.replace(tmp, p)
                break
            except PermissionError:
                time.sleep(0.02)
    except OSError:
        pass


if __name__ == '__main__' and _early_status_dir() is not None:
    try:
        _early_status_dir().mkdir(parents=True, exist_ok=True)
        sys.stderr = open(_early_status_dir() / 'prepare-helper.log', 'a', encoding='utf-8', errors='replace', buffering=1)
        sys.stderr.write('\n--- ' + time.strftime('%Y-%m-%d %H:%M:%S') + ' Prepare helper started (Python ' +
                         sys.version.split()[0] + ')\n')
    except OSError:
        pass

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
try:
    from mp4_launcher_pipeline import (status_write as _status_write_04e, safe_category, private_is_valid, extracted,
                                       workspace_cache_path, select_packages, run_private_tool, make_env, PipelineError)
    import mp4_launcher_pipeline as _p04e
    from mp4_host import HOST_MODULE
    from mp4_native_abi import AbiError, inspect_dll, make_runtime_id
    from mp4_native_compile import sha
    from mp4_native_opt import validate_generation_dir
    from mp4_bundle import BundleError, verify as verify_bundle
except Exception:  # (Run 206: a missing or broken Prepare file: say so instead of vanishing)
    import traceback
    traceback.print_exc()
    _early_blocked('PREPARE_HELPER_FAILED')
    raise SystemExit(1)

STAGES = {'SELECTING_FILES', 'EXTRACTING_EXEFS', 'IMPORTING_ROMFS', 'GENERATING_CODE', 'COMPILING_NATIVE',
          'LINKING_ABI', 'VALIDATING', 'READY', 'BLOCKED'}
_p04e.STAGES = set(_p04e.STAGES) | STAGES  # (the shared writer validates against this set)

TITLE_ID = '010019A01E2F2000'
UPDATE_MAIN_ID = bytes.fromhex('8275fbe1ec5191c2')  # exefs/main build id, 1.1.0 (launcher.mm build_version)
UPDATE_MAIN_HEX = '8275FBE1EC5191C2'
# PERF2c: tested guarded timing hooks, with QA-001 discovery/QA-002 ABI and O1 preserved.
# Separate roots preserve the accepted PERF2b DLL/generated C for matched rollback.
# MP4-ID1: the same PERF2c game code linked for mp4recomp.exe (mp4_host). Its own folder: the PERF2c DLL (linked for
# lasrecomp.exe) stays untouched as the rollback pair. Same generated C and objects: an ID1 Prepare relinks from the
# PERF2c objects (all reused by content hash) instead of compiling again.
DLL_REL = Path('ID1-RT-O1') / 'update' / 'lasgame-id1-rt-o1.dll'
GEN_REL = Path('PERF2C-RT-generated') / 'update'
CACHE_OBJ_RELS = (Path('PERF2C-RT-O1') / 'update' / 'obj', Path('QA001-O1') / 'update' / 'obj',
                  Path('PERF1-O1') / 'update' / 'obj')


def status(f, stage, detail='', done=0, total=0):
    try:
        _status_write_04e(f, stage, detail, units_done=done, units_total=total)
    except PermissionError:  # (Run 208: still locked after the retries - a progress update can be skipped, a result not)
        if stage in ('READY', 'BLOCKED'):
            raise
        note('Status file busy: skipped one progress update (' + stage + ')')


_LOG = None  # stage\MP4-UI-02\prepare.log: what Prepare found, ran and skipped, in words (local, private paths are fine)


def redact_user(text):
    """AUD01-020: the user's profile folder (USERPROFILE / HOME) as <USER>, so prepare.log can be shared."""
    home = os.environ.get('USERPROFILE') or os.environ.get('HOME') or ''
    home = home.rstrip('\\/')
    if len(home) < 4:
        return text
    pat = re.compile(''.join(r'[\\/]' if c in '\\/' else re.escape(c) for c in home), re.IGNORECASE)
    return pat.sub('<USER>', text)


def note(msg):
    line = time.strftime('%Y-%m-%d %H:%M:%S') + '  ' + redact_user(msg)
    if _LOG:
        try:
            with _LOG.open('a', encoding='utf-8') as f:
                f.write(line + '\n')
        except OSError:
            pass


def expected_identity(source, stage_dir, make_exe):
    """Expected full game-library identity for the current runtime Makefile and 1.1.0 update."""
    return make_runtime_id(source, stage_dir, make_exe) + '-' + UPDATE_MAIN_HEX


def validate_accepted_dll(dll, expected_id):
    """Validate an optimized -O1 game DLL offline (no LoadLibrary): .id match, build manifest, SHA-256, and PE+ ABI."""
    dll = Path(dll)
    sidecar = Path(str(dll) + '.id')
    manifest = Path(str(dll) + '.build.json')
    if dll.is_symlink() or not dll.is_file() or sidecar.is_symlink() or not sidecar.is_file():
        return None
    actual_id = sidecar.read_text(encoding='ascii', errors='replace').strip()
    if actual_id != expected_id:
        return None
    if manifest.is_symlink() or not manifest.is_file():
        return None
    try:
        meta = json.loads(manifest.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return None
    if meta.get('result') != 'LINKED_NOT_YET_RUN' or meta.get('identity') != expected_id:
        return None
    flags_list = meta.get('flags') or []
    if meta.get('opt') != 'O1' or '-O1' not in flags_list:
        return None
    recorded_sha = (meta.get('dll') or {}).get('sha256', '').lower()
    if not recorded_sha:
        return None
    actual_sha = sha(dll).lower()
    if actual_sha != recorded_sha:
        return None
    try:
        ins = inspect_dll(dll, expected_id)
    except AbiError:
        return None
    if not (ins.get('export') and ins.get('host_import') and ins.get('embedded_id')):
        return None  # (MP4-ID1: also a DLL linked for another program file, e.g. lasrecomp.exe: relinked below)
    return {
        'identity': actual_id,
        'opt': meta.get('opt'),
        'flags': flags_list,
        'compiler': meta.get('compiler', ''),
        'config_digest': meta.get('config_digest', ''),
        'inputs_sha256': (meta.get('inputs') or {}).get('inputs_sha256', ''),
        'dll_sha256': actual_sha,
        'dll_bytes': dll.stat().st_size,
        'static_checks': ins,
        'host': meta.get('host'),  # (MP4-ID1: program file, import library and .exe hashes it was linked with)
    }


def has_dll(private, expected_id=None):
    dll = private / DLL_REL
    if expected_id is not None:
        return validate_accepted_dll(dll, expected_id) is not None
    return dll.is_file() and Path(str(dll) + '.id').is_file()


class Layout:
    """Where Prepare's inputs and outputs are: the dev workspace (as before) or an installation (AUD01-002B)."""

    def __init__(self, workspace=None, install=None):
        self.install = install
        if install is not None:
            prep = install / 'prepare'
            self.source = prep / 'src'
            self.preview = install          # (a chosen game folder may not be inside the installation either)
            self.stage_dir = prep / 'status'
            self.game = prep / 'game'
            self.work = prep / 'work'
            self.private_globs = ((prep / 'work', 'game-*'),)
            self.tool_roots = (install,)
            self.exefs_tools = ('tools/mp4exefs.exe',)
            self.romfs_tools = ('tools/zaimport.exe',)
        else:
            self.source = workspace / 'source'
            self.preview = workspace / 'preview'
            self.stage_dir = workspace / 'stage' / 'MP4-UI-02'
            self.game = workspace / 'local-private' / 'claude-game'
            self.work = workspace / 'cache'
            self.private_globs = ((workspace / 'local-private', 'MP4-*'), (workspace / 'cache', 'game-*'))
            self.tool_roots = (workspace,)
            self.exefs_tools = ('preview/*/tools/mp4exefs.exe',)
            self.romfs_tools = ('claude-dev/romfsimport/zaimport.exe', 'preview/*/tools/zaimport.exe')

    def cache_path(self, selected):
        """A new private work folder for this game folder: cache/game-<hash> (dev), prepare/work/game-<hash>."""
        return self.work / workspace_cache_path(self.work, selected).name


def find_private(layout, selected, expected_id=None):
    """The private work folder: the chosen folder's own, the cache for it, or any existing one in local-private /
    cache (the newest first; one with a valid accepted O1 DLL before one without)."""
    cands = []
    if selected:
        cands += [selected, selected / 'MP4ReCOMP-private', layout.cache_path(selected)]
    for parent, pattern in layout.private_globs:
        if parent.is_dir():
            found = [p for p in parent.glob(pattern) if not p.is_symlink()]  # (AUD01-017: before stat: dangling links)
            cands += sorted(found, key=lambda p: p.stat().st_mtime, reverse=True)
    ok = [c for c in cands if c.is_dir() and not c.is_symlink() and extracted(c)]
    for c in ok:
        if has_dll(c, expected_id):
            return c
    return ok[0] if ok else None


def game_ready(game):
    main = game / 'exefs' / 'main'
    romfs = game / 'romfs.bin'
    if not main.is_file() or not romfs.is_file() or romfs.stat().st_size < (1 << 30):
        return False
    with main.open('rb') as f:
        f.seek(0x40)
        return f.read(8) == UPDATE_MAIN_ID


def find_tool(roots, names):
    for root in roots:
        for rel in names:
            for p in sorted(root.glob(rel)):
                if p.is_file() and not p.is_symlink():
                    return p
    return None


def packages(selected):
    """prod.keys and the .xci / .nsp files in the chosen folder (or one level down), as 20-IMPORT-ROMFS reads them."""
    if not selected or not selected.is_dir():
        raise PipelineError('NEED_GAME_FOLDER')
    keys, pkgs, compressed = None, [], False
    for depth_dir in [selected] + [d for d in selected.iterdir()
                                   if d.is_dir() and not d.is_symlink() and d.name != 'MP4ReCOMP-private']:
        for f in depth_dir.iterdir():
            if f.is_symlink() or not f.is_file():  # (AUD01-017: links are not followed)
                continue
            low = f.name.lower()
            if low in ('prod.keys', 'prod.keys.txt') and keys is None:
                keys = f
            elif f.suffix.lower() in ('.xci', '.nsp'):
                pkgs.append(f)
            elif f.suffix.lower() in ('.xcz', '.nsz'):
                compressed = True
    if compressed and not pkgs:
        raise PipelineError('COMPRESSED_PACKAGES')
    if not keys:
        raise PipelineError('PROD_KEYS_NOT_FOUND')
    if not pkgs:
        raise PipelineError('NO_GAME_PACKAGES')
    return keys, pkgs


def game_folder(layout, selected):
    """The chosen game folder, resolved. Dev workspace: outside source/ and preview/ (as before). Installation (Run 206):
    anywhere but inside the installation itself - a game folder that also holds the installation or other files is fine."""
    if layout.install is None:
        return private_is_valid(selected, layout.source, layout.preview)
    if selected.is_symlink() or not selected.is_dir():
        raise PipelineError('GAME_FOLDER_NOT_FOUND')
    p, inst = selected.resolve(strict=True), layout.install.resolve(strict=True)
    if p == inst or inst in p.parents:
        raise PipelineError('UNSAFE_GAME_FOLDER_LOCATION')
    return p


def chosen_packages(selected):
    """Exactly one .xci, one .nsp and prod.keys at the top of the game folder (other files and folders are ignored).
    On a refusal, prepare.log says what was found."""
    try:
        return select_packages(selected)
    except PipelineError:
        files = sorted(x.name for x in selected.iterdir() if x.is_file() and not x.is_symlink())
        found = {k: [n for n in files if ok(n.lower())] for k, ok in
                 (('.xci', lambda n: n.endswith('.xci')), ('.nsp', lambda n: n.endswith('.nsp')),
                  ('prod.keys', lambda n: n in ('prod.keys', 'prod.keys.txt')))}
        note('The game folder needs exactly one .xci, one .nsp and prod.keys at its top; found: ' +
             '; '.join(f'{k} x{len(v)}' + (' (' + ', '.join(v) + ')' if v else '') for k, v in found.items()))
        raise


def import_romfs(layout, selected, game, status_file):
    if layout.install is not None:  # (Run 206: the same three files as the ExeFS step - nothing else in the folder)
        xci, nsp, keys = chosen_packages(selected)
        pkgs = [xci, nsp]
    else:
        keys, pkgs = packages(selected)
    tool = find_tool(layout.tool_roots, layout.romfs_tools)
    if not tool:
        raise PipelineError('ROMFS_IMPORTER_MISSING')
    game.mkdir(parents=True, exist_ok=True)
    log = game.parent / 'MP4-UI-02-import.private.log'
    status(status_file, 'IMPORTING_ROMFS', total=1000)
    args = [str(tool), '--title', TITLE_ID, str(keys), str(game)] + [str(p) for p in pkgs]
    with log.open('wb') as out, subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                                 stderr=subprocess.STDOUT) as proc:
        last = -1
        for raw in proc.stdout:
            out.write(raw)
            m = re.match(rb'^progress (\d+) (\d+)\s*$', raw)
            if m and int(m.group(2)) > 0:
                done = min(1000, int(1000 * int(m.group(1)) / int(m.group(2))))
                if done != last:
                    status(status_file, 'IMPORTING_ROMFS', done=done, total=1000)
                    last = done
        rc = proc.wait()
    if rc != 0:
        raise PipelineError('ROMFS_IMPORT_FAILED')
    if not game_ready(game):
        raise PipelineError('ROMFS_IMPORT_INCOMPLETE')


LIFT_MODULES = ('main', 'sdk', 'subsdk0')  # (mp4_full_lift.MODULES, in its order)


def run_lift(cmd, log, cwd, status_file):
    """mp4_full_lift.py with progress (Run 206: the longest step showed none): its "<module>: a/b functions" lines
    become units of 1000 per module. The output still goes only to the private log."""
    log.parent.mkdir(parents=True, exist_ok=True)
    total = 1000 * len(LIFT_MODULES)
    status(status_file, 'GENERATING_CODE', total=total)
    with log.open('wb') as out, subprocess.Popen([str(x) for x in cmd], cwd=cwd, stdin=subprocess.DEVNULL,
                                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        last = -1
        for raw in proc.stdout:
            out.write(raw)
            m = re.match(rb'^\s+(\w+): (\d+)/(\d+) functions', raw)
            if m and m.group(1).decode() in LIFT_MODULES and int(m.group(3)) > 0:
                i = LIFT_MODULES.index(m.group(1).decode())
                done = min(total, 1000 * i + min(1000, 1000 * int(m.group(2)) // int(m.group(3))))
                if done != last:
                    status(status_file, 'GENERATING_CODE', done=done, total=total)
                    last = done
        return proc.wait() == 0


def cpu_has_avx2():
    """The generated game code is compiled for AVX2 (AUD01-002B: say so before an hour of work, not after)."""
    if os.name != 'nt':
        return True
    try:
        import ctypes
        return bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))  # PF_AVX2_INSTRUCTIONS_AVAILABLE
    except (AttributeError, OSError):
        return True  # (unknown: let the compile decide)


def python_packages_ok():
    """gen.py (mp4_full_lift.py) needs capstone and unicorn, nso.py lz4."""
    import importlib.util
    return all(importlib.util.find_spec(m) is not None for m in ('capstone', 'unicorn', 'lz4'))


def check_install(layout):
    """AUD01-002B: an installation's Prepare files are whole and this PC can run them."""
    try:
        manifest = verify_bundle(layout.source, full=True)
    except BundleError as e:
        raise PipelineError(str(e)) from None
    if not python_packages_ok():
        raise PipelineError('TOOLS_DAMAGED')
    if not cpu_has_avx2():
        raise PipelineError('CPU_NEEDS_AVX2')
    return manifest


def cache_objects(private):
    """Objects to reuse: the first cache folder that has any (an empty folder left by an earlier stop is skipped)."""
    for rel in CACHE_OBJ_RELS:
        d = private / rel
        if d.is_dir() and not d.is_symlink() and next(d.rglob('*.o'), None) is not None:
            return d
    return None


def _write_pointer_atomic(pointer, game_line, dll_line):
    from mp4_launcher_pipeline import replace_retrying
    tmp = pointer.with_suffix('.pending')
    tmp.write_text(str(game_line) + '\n' + str(dll_line) + '\n', encoding='utf-8', newline='\n')
    try:
        replace_retrying(tmp, pointer, 1.0)
    except PermissionError:
        pointer.write_text(str(game_line) + '\n' + str(dll_line) + '\n', encoding='utf-8', newline='\n')
        try:
            tmp.unlink()
        except OSError:
            pass


def run(layout, selected, status_file, pointer, *, mode='prepare', preflight_only=False):
    if not isinstance(layout, Layout):  # (a dev workspace folder, as before AUD01-002B)
        layout = Layout(workspace=layout)
    source, preview, stage_dir = layout.source, layout.preview, layout.stage_dir
    standalone = layout.install is not None
    if standalone:
        import mp4_standalone
        mp4_standalone.check_writable(layout)
    stage_dir.mkdir(parents=True, exist_ok=True)
    if not (source / 'tools' / 'mp4inspect').is_dir():
        raise PipelineError('WORKSPACE_NOT_READY')
    stamp = time.strftime('%Y%m%dT%H%M%S')
    global _LOG
    _LOG = stage_dir / 'prepare.log'
    if standalone and mode == 'discard':
        note('Discarding incomplete preparation staging')
        mp4_standalone.discard_staging(layout)
        status(status_file, 'READY')
        return 0
    if not preflight_only:
        note(f'Prepare ({mode}) started' + (' with the folder ' + str(selected) if selected else ' (no folder chosen)') +
             (' (installation: ' + str(layout.install) + ')' if layout.install is not None else ''))
    status(status_file, 'SELECTING_FILES')
    if standalone:
        manifest = check_install(layout)
        clang, make = mp4_standalone.toolchain(layout), None
        if not preflight_only:
            note('Prepare files verified (prepare\\manifest.json)')
    else:
        if selected:
            selected = game_folder(layout, selected)
        clang, make = make_env()
    try:
        want_id = expected_identity(source, stage_dir, make)
    except AbiError as exc:
        raise PipelineError(str(exc)) from None
    if not preflight_only:
        note('Expected runtime/game DLL identity: ' + want_id)
    if layout.install is not None:  # (AUD01-002B: the Prepare files must be the program's own)
        try:
            exe_id = json.loads((layout.install / (HOST_MODULE + '.gamelib-id.json')).read_text(encoding='utf-8'))
            mp4_standalone.validate_host(layout, exe_id, manifest)
            exe_id = exe_id.get('identity')
        except (OSError, ValueError, AttributeError):
            exe_id = None
        if exe_id != want_id:
            note('The program says its game library is ' + str(exe_id) + ', the Prepare files make ' + want_id)
            raise PipelineError('PREPARE_FILES_DAMAGED')

    if standalone and preflight_only:
        res = mp4_standalone.preflight(layout, selected, want_id=want_id, validate_dll_fn=validate_accepted_dll)
        if res['ok']:
            status(status_file, 'READY')
            return 0
        status(status_file, 'BLOCKED', res['category'])
        return 1

    input_kind = ''
    if standalone:
        mp4_standalone.write_state(layout, 'RUNNING', mode=mode, stage='SELECTING_FILES', game_verified=False)

    # 1-2: the private work folder (ExeFS modules; later the generated C and the O1 DLL)
    if standalone:
        private, game, input_kind = mp4_standalone.stage_with_kind(
            layout, selected, lambda *a, **kw: status(status_file, *a, **kw), mode=mode,
        )
        mp4_standalone.write_state(layout, 'RUNNING', mode=mode, stage='GENERATING_CODE',
                                   input_kind=input_kind, game_verified=True)
        note(f'Verified Switch 1 1.1.0 input ({input_kind}). Mode: {mode}.')
    else:
        private = find_private(layout, selected, want_id)
        game = layout.game
    if private is not None and not standalone:
        note('Game code work folder: ' + str(private) + ' (reused)')
    if private is None:
        xci, nsp, keys = chosen_packages(selected) if selected else (None, None, None)
        if not selected:
            raise PipelineError('NEED_GAME_FOLDER')
        private = layout.cache_path(selected)
        private.parent.mkdir(parents=True, exist_ok=True)
        extractor = find_tool(layout.tool_roots, layout.exefs_tools)
        if not extractor:
            raise PipelineError('EXEFS_EXTRACTOR_NOT_INSTALLED')
        status(status_file, 'EXTRACTING_EXEFS')
        note('Extracting the ExeFS modules into ' + str(private))
        if not run_private_tool([extractor, '--extract', keys, xci, nsp, private],
                                private.parent / 'MP4-UI-02-extract.private.log'):
            raise PipelineError('EXEFS_EXTRACTION_FAILED')
        if not extracted(private):
            raise PipelineError('EXEFS_EXTRACTION_INCOMPLETE')

    # 3: the game data the runtime reads (exefs\ + romfs.bin, the 1.1.0 update applied)
    if game_ready(game):
        note('Game data: ' + str(game) + ' (1.1.0 exefs and romfs.bin found, reused)')
    elif standalone:
        raise PipelineError('INPUT_MISMATCH')
    else:
        note('Game data missing or not 1.1.0: importing into ' + str(game))
        import_romfs(layout, selected, game, status_file)
        note('Game data imported')

    # 4: generated C (QA-001 discovery fixes), then the optimized -O1 game DLL - only what is missing
    if standalone and mode == 'rebuild':
        # Non-destructive Rebuild: build into isolated prepare/work/rebuild/ so live prepare/build/ stays playable on failure
        import shutil
        work_build = mp4_standalone.rebuild_work_dir(layout)
        if work_build.exists():
            shutil.rmtree(work_build, ignore_errors=True)
        work_build.mkdir(parents=True, exist_ok=True)
        mp4_standalone.sync_update_exefs(game, work_build)
        build_root = work_build
    else:
        build_root = private

    dll = build_root / DLL_REL
    gen_dir = build_root / GEN_REL
    live_dll = mp4_standalone.canonical_dll_path(layout) if standalone else dll
    dll_meta = None
    if mode != 'rebuild':
        if standalone:
            dll_meta = validate_accepted_dll(live_dll, want_id)
            if dll_meta is not None:
                from mp4_host import implib_path
                if (dll_meta.get('host') or {}).get('implib_sha256') != sha(implib_path(source)):
                    dll_meta = None
                else:
                    dll = live_dll
        if dll_meta is None:
            dll_meta = validate_accepted_dll(dll, want_id)
            if standalone and dll_meta is not None:
                from mp4_host import implib_path
                if (dll_meta.get('host') or {}).get('implib_sha256') != sha(implib_path(source)):
                    dll_meta = None
    if dll_meta is not None:
        note('Accepted -O1 game DLL: ' + str(dll) + ' (verified id=' + want_id + ' sha256=' +
             dll_meta['dll_sha256'][:16] + ', reused)')
    else:
        note('No verified -O1 game DLL matching ' + want_id + ': generating / compiling what is missing')
        gen_ok = False
        if mode != 'rebuild' and gen_dir.is_dir():
            try:
                validate_generation_dir(gen_dir, source)
                gen_ok = True
                note('Generated C: ' + str(gen_dir) + ' (validated, reused)')
            except Exception:
                gen_ok = False
        if not gen_ok:
            if standalone:
                mp4_standalone.write_state(layout, 'RUNNING', mode=mode, stage='GENERATING_CODE',
                                           input_kind=input_kind, game_verified=True)
            status(status_file, 'GENERATING_CODE')
            note('Generating C with current tools/gen.py into ' + str(gen_dir))
            if not run_lift([sys.executable, '-B', source / 'tools/mp4inspect/mp4_full_lift.py', build_root,
                             '--release', 'update', '--out-dir', gen_dir, '--report', stage_dir / f'lift-{stamp}.txt',
                             *(['--updated-only'] if standalone else [])],
                            build_root / 'MP4-UI-02-lift.private.log', source, status_file):
                raise PipelineError('GENERATOR_FAILED')
        try:
            units, _ = validate_generation_dir(gen_dir, source)
        except Exception:
            raise PipelineError('GENERATED_CODE_NOT_VERIFIED') from None
        if standalone:
            mp4_standalone.write_state(layout, 'RUNNING', mode=mode, stage='COMPILING_NATIVE',
                                       input_kind=input_kind, game_verified=True)
        note(f'Compiling and linking -O1 game DLL ({len(units)} units, memory-bounded workers)')
        out_dir = dll.parent
        opt_cmd = [sys.executable, '-B', source / 'tools/mp4inspect/mp4_native_opt.py', build_root,
                   '--source', source, '--clang', clang, *([] if standalone else ['--make', make]),
                   '--opt', 'O1', '--jobs', '0',
                   '--gen-dir', gen_dir, '--out-dir', out_dir, '--dll-name', dll.name,
                   '--allow-input-change', '--allow-id-change',
                   '--report', stage_dir / f'opt-o1-{stamp}.json',
                   '--status-file', status_file]
        if standalone:
            # Reuse verified .o objects on resume/repair (out_dir/obj itself is checked automatically by mp4_native_opt);
            # clean rebuild intentionally skips object reuse.
            cache_obj = None
            if mode != 'rebuild':
                cand_obj = private / DLL_REL.parent / 'obj'
                if cand_obj.is_dir() and next(cand_obj.rglob('*.o'), None) is not None:
                    cache_obj = cand_obj
        else:
            cache_obj = cache_objects(private)
        if cache_obj is not None:
            note('Reusing verified objects from ' + str(cache_obj))
            opt_cmd += ['--cache-from', cache_obj]
        if not run_private_tool(opt_cmd, build_root / 'MP4-UI-02-compile-o1.private.log', cwd=source):
            raise PipelineError('NATIVE_COMPILE_FAILED')
        status(status_file, 'VALIDATING')
        dll_meta = validate_accepted_dll(dll, want_id)
        if dll_meta is None:
            raise PipelineError('ABI_VALIDATION_FAILED')
        if standalone:
            from mp4_host import implib_path
            if (dll_meta.get('host') or {}).get('implib_sha256') != sha(implib_path(source)):
                raise PipelineError('ABI_VALIDATION_FAILED')

    # 5: ready - promote canonical build DLL (standalone), atomically update mp4-game.txt, write receipt, clean stale work
    if standalone:
        if dll.resolve() != live_dll.resolve():
            dll = mp4_standalone.promote_dll(dll, layout)
            note('Promoted verified game DLL to ' + str(dll))
        # On clean rebuild success, promote rebuild's obj cache into active work and remove rebuild staging
        if mode == 'rebuild' and build_root.resolve() != private.resolve():
            import shutil
            active_obj = private / DLL_REL.parent / 'obj'
            new_obj = build_root / DLL_REL.parent / 'obj'
            if new_obj.is_dir():
                if active_obj.exists():
                    shutil.rmtree(active_obj, ignore_errors=True)
                active_obj.parent.mkdir(parents=True, exist_ok=True)
                shutil.move(str(new_obj), str(active_obj))
            active_gen = private / GEN_REL
            if gen_dir.is_dir():
                if active_gen.exists():
                    shutil.rmtree(active_gen, ignore_errors=True)
                active_gen.parent.mkdir(parents=True, exist_ok=True)
                shutil.move(str(gen_dir), str(active_gen))

    receipt_path = stage_dir / 'selected-dll-receipt.json'
    receipt_tmp = receipt_path.with_suffix('.pending')
    try:
        rel_dll = dll.resolve().relative_to((layout.install or layout.source.parent).resolve()).as_posix()
    except ValueError:
        rel_dll = dll.name
    receipt = {
        'milestone': 'ID1',
        'host_module': HOST_MODULE,
        'selected_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
        'expected_identity': want_id,
        'dll_rel': rel_dll,
        'dll_name': dll.name,
        **dll_meta,
    }
    receipt_tmp.write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    os.replace(receipt_tmp, receipt_path)
    note('Wrote selected DLL receipt: ' + str(receipt_path))
    if pointer:
        if standalone:
            inst_root = layout.install.resolve()
            ptr_game = game.resolve().relative_to(inst_root).as_posix()
            ptr_dll = dll.resolve().relative_to(inst_root).as_posix()
        else:
            ptr_game, ptr_dll = str(game), str(dll)
        _write_pointer_atomic(pointer, ptr_game, ptr_dll)
        note('Atomically promoted ' + str(pointer) + ' -> ' + ptr_dll)
    if standalone:
        mp4_standalone.cleanup_stale_work(layout, keep_active=True)
        mp4_standalone.write_state(layout, 'READY', mode=mode, stage='READY', input_kind=input_kind, game_verified=True)
    status(status_file, 'READY')
    note('READY')
    return 0


def main():
    ap = argparse.ArgumentParser()
    where = ap.add_mutually_exclusive_group(required=True)
    where.add_argument('--workspace', type=Path)
    where.add_argument('--install', type=Path)
    ap.add_argument('--selected', type=Path)
    ap.add_argument('--status', type=Path, required=True)
    ap.add_argument('--pointer', type=Path)
    ap.add_argument('--mode', choices=('prepare', 'repair', 'rebuild', 'discard'), default='prepare')
    ap.add_argument('--preflight', action='store_true')
    a = ap.parse_args()
    selected = a.selected if a.selected and str(a.selected).strip() else None
    layout = None
    try:
        layout = (Layout(install=a.install.resolve(strict=True)) if a.install is not None
                  else Layout(workspace=a.workspace.resolve(strict=True)))
        global _LOG
        if _LOG is None and layout.stage_dir.is_dir():
            _LOG = layout.stage_dir / 'prepare.log'
        return run(layout, selected, a.status, a.pointer, mode=a.mode, preflight_only=a.preflight)
    except Exception as e:  # (Run 206: every stop is reported - an unexpected error as PREPARE_HELPER_FAILED)
        if isinstance(e, PipelineError):
            category = str(e)
        elif isinstance(e, (OSError, ValueError)):
            category = 'INTERNAL_IO_ERROR'
        else:
            category = 'PREPARE_HELPER_FAILED'
            import traceback
            traceback.print_exc()
        if not a.preflight:
            note('STOPPED: ' + category + ('' if isinstance(e, PipelineError) else ' (' + repr(e)[:200] + ')'))
        if layout is not None and layout.install is not None and not a.preflight:
            try:
                import mp4_standalone
                prev = mp4_standalone.read_state(layout)
                mp4_standalone.write_state(
                    layout, 'BLOCKED', mode=a.mode, stage=prev.get('stage', 'SELECTING_FILES'),
                    category=category, input_kind=prev.get('input_kind', ''),
                    game_verified=mp4_standalone.verify_staged_game(layout.game, full_romfs_hash=False),
                )
            except Exception:
                pass
        try:
            status(a.status, 'BLOCKED', category)
        except (OSError, PipelineError) as e2:
            note('Could not write the stop to the status file: ' + repr(e2)[:200])
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
