#!/usr/bin/env python3
"""MP4-04E: launcher-managed *local* prepare with live, sanitized progress.

Nothing in the prepared game or output is uploaded. A successful startup attempt
is NOT equivalent to boot success; the existing bounded 04B runtime runner is used.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from mp4_native_compile import validate_generation
from mp4_native_abi import full_library_id, inspect_dll
from mp4_init_start import validate as validate_abi
from mp4_startup_failure import STAGES as STARTUP_STAGES, EXIT_CATEGORIES

STAGES = {
    'SELECTING_FILES', 'EXTRACTING_EXEFS', 'GENERATING_CODE', 'COMPILING_NATIVE',
    'LINKING_ABI', 'TESTING_STARTUP', 'INPUT_READY', 'GENERATION_REUSED',
    'NATIVE_LIBRARY_REUSED', 'STARTUP_FINISHED', 'STARTUP_CRASHED', 'BLOCKED',
}

class PipelineError(Exception):
    pass


def safe_category(value):
    """Status file must never contain game paths, keys, disassembly or trace data."""
    value = str(value).upper().replace('-', '_')
    return value if re.fullmatch(r'[A-Z0-9_]{1,64}', value) else 'INTERNAL_ERROR'


def status_write(status_file: Path, stage: str, detail: str = '', *,
                 units_done: int = 0, units_total: int = 0):
    """Atomic, four-line, ASCII-only UI protocol. Never include private paths."""
    if stage not in STAGES:
        raise PipelineError('INVALID_STAGE')
    if (not isinstance(units_done, int) or not isinstance(units_total, int) or
        not 0 <= units_done <= units_total <= 100000):
        raise PipelineError('INVALID_PROGRESS')
    status_file.parent.mkdir(parents=True, exist_ok=True)
    message = (f'stage={stage}\ncategory={safe_category(detail) if detail else "NONE"}\n'
               f'units_done={units_done}\nunits_total={units_total}\n')
    temp = status_file.with_suffix('.pending')
    temp.write_text(message, encoding='ascii', newline='\n')  # (the launcher allows only these characters on a line)
    try:
        replace_retrying(temp, status_file, 0.25)
    except PermissionError:
        # (Run 208: on some PCs the swap stays refused - the file is held without delete sharing. The launcher opens it
        # with read/write sharing, so writing it in place still works; it checks all four lines, so a half-written
        # file is just skipped until its next read. The launcher reads the final status after Prepare has exited.)
        with open(status_file, 'w', encoding='ascii', newline='\n') as f:
            f.write(message)
        try:
            temp.unlink()
        except OSError:
            pass


def replace_retrying(temp, target, seconds=2.0):
    """os.replace, retried for a moment: Windows refuses to replace a file another process has open, and the launcher
    opens the status file twice a second to read it (Run 208: "Access is denied" stopped Prepare)."""
    deadline = time.monotonic() + seconds
    while True:
        try:
            os.replace(temp, target)
            return
        except PermissionError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.02)


def parse_compile_progress(raw: bytes, expected_total: int):
    """Extract only compiler counters from PRIVATE log, never paths or output."""
    matches = re.findall(rb'\[03A\] (\d{1,6})/(\d{1,6}) units processed;', raw[-8192:])
    for done, total in reversed(matches):
        d, t = int(done), int(total)
        if t == expected_total and 0 <= d <= t:
            return d
    return 0


def private_is_valid(p: Path, source: Path, preview: Path):
    if p.is_symlink() or not p.is_dir():
        raise PipelineError('GAME_FOLDER_NOT_FOUND')
    p = p.resolve(strict=True)
    source = source.resolve(strict=True)
    preview = preview.resolve(strict=True)
    if p in (source, preview) or source in p.parents or preview in p.parents or p in source.parents:
        raise PipelineError('UNSAFE_GAME_FOLDER_LOCATION')
    return p


def extracted(p):
    return all((p / version / module).is_file() and not (p / version / module).is_symlink()
               for version in ('base', 'update')
               for module in ('main', 'sdk', 'subsdk0', 'main.npdm', 'rtld'))

def workspace_cache_path(workspace: Path, selected: Path):
    """Place new private artifacts under the workspace, not beside game dumps."""
    from hashlib import sha256
    digest = sha256(os.fsencode(str(selected))).hexdigest()[:16]
    return workspace / 'cache' / ('game-' + digest)


def select_packages(p):
    """Fail rather than guess when multiple games or updates are in one folder."""
    files = [x for x in p.iterdir() if x.is_file() and not x.is_symlink()]
    xci = [x for x in files if x.suffix.lower() == '.xci']
    nsp = [x for x in files if x.suffix.lower() == '.nsp']
    keys = [x for x in files if x.name.lower() in ('prod.keys','prod.keys.txt')]
    if not (len(xci) == len(nsp) == len(keys) == 1):
        raise PipelineError('NEED_ONE_XCI_ONE_NSP_AND_PROD_KEYS')
    return xci[0], nsp[0], keys[0]


def run_private_tool(cmd, log, *, cwd=None, compile_status=None):
    """Private tool output stays local; only verified compile counters leave logs."""
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open('wb') as out:
        try:
            args = [str(x) for x in cmd]
            if compile_status is None:
                return subprocess.run(args, cwd=cwd, stdin=subprocess.DEVNULL,
                                      stdout=out, stderr=subprocess.STDOUT, check=False).returncode == 0
            status_file, total = compile_status
            status_write(status_file, 'COMPILING_NATIVE', units_total=total)
            with subprocess.Popen(args, cwd=cwd, stdin=subprocess.DEVNULL,
                                  stdout=out, stderr=subprocess.STDOUT) as proc:
                last = -1
                while proc.poll() is None:
                    out.flush()
                    try:
                        with log.open('rb') as reader:
                            reader.seek(max(0, reader.seek(0, os.SEEK_END) - 8192))
                            done = parse_compile_progress(reader.read(), total)
                    except OSError:
                        done = 0
                    if done > last:
                        status_write(status_file, 'COMPILING_NATIVE', units_done=done, units_total=total)
                        last = done
                    time.sleep(0.4)
                return proc.returncode == 0
        except OSError:
            return False


def make_env():
    root = Path(os.environ.get('MSYS2_ROOT', r'C:\msys64'))
    ucrt = root / 'ucrt64' / 'bin'
    msys = root / 'usr' / 'bin'
    if not (ucrt / 'clang.exe').is_file() or not (msys / 'make.exe').is_file():
        raise PipelineError('MSYS2_TOOLCHAIN_MISSING')
    os.environ['PATH'] = str(ucrt) + os.pathsep + str(msys) + os.pathsep + os.environ.get('PATH', '')
    os.environ['PYTHONUTF8'] = '1'
    return ucrt / 'clang.exe', msys / 'make.exe'


def library_ready(private, source, preview, make):
    try:
        validate_abi(private, source, preview, make)
        return True
    except Exception:
        return False


def startup_details(raw: str):
    """Only values from the already-sanitized 04B report are allowed."""
    def field(name):
        m = re.search(r'(?m)^' + name + r'=([^\r\n]{1,80})$', raw)
        return m.group(1) if m else ''
    known_categories = set(EXIT_CATEGORIES.values()) | {
        'EXIT_ZERO', 'WATCHDOG_TIMEOUT', 'CHILD_NOT_STARTED',
        'PROCESS_EXIT_NONZERO', 'WINDOWS_EXCEPTION_OR_PROCESS_EXIT_OTHER'}
    code = field('child_exit_code_hex')
    if not re.fullmatch(r'0x[0-9A-F]{8}', code): code = 'NOT_AVAILABLE'
    category = field('child_exit_category')
    if category not in known_categories: category = 'UNCLASSIFIED'
    last = field('last_verified_stage')
    if last not in STARTUP_STAGES: last = 'NOT_AVAILABLE'
    hle = field('hle_dispatch_observed')
    if hle not in ('YES', 'NO'): hle = 'UNKNOWN'
    state = field('result')
    if state not in ('STARTUP_FAILURE_CAPTURED','STARTUP_TIMEOUT_CAPTURED',
                     'STARTUP_CHILD_EXITED_ZERO','STARTUP_PROGRESS_INVALID',
                     'STARTUP_NOT_REACHED','PRECHECK_BLOCKED'):
        state = 'UNCLASSIFIED'
    # The 04B child reports only validated SDK symbol names, not source or data.
    symbol = field('last_hle_symbol')
    if symbol not in ('<rtld_init_sdk>','<rtld_init_main>','<rtld_fini>','NONE_RECORDED') and not re.fullmatch(
            r'(?:_ZN2nn|_ZNSt3__|nvn)[A-Za-z0-9_]{1,120}', symbol):
        symbol = 'NONE_RECORDED'
    allowed_hints = {label for _, label in __import__('mp4_startup_failure').LOG_HINTS} | {
        'NONE_RECOGNIZED', 'LOG_UNAVAILABLE'}
    hint = field('private_log_hint')
    if hint not in allowed_hints: hint = 'LOG_UNAVAILABLE'
    return dict(child_exit_code_hex=code, child_exit_category=category,
                last_verified_stage=last, hle_dispatch_observed=hle,
                last_hle_symbol=symbol, private_log_hint=hint, startup_result=state)


def summary_write(workspace: Path, result: str, detail: str = '', startup=None):
    """Top-level shareable report. No paths, addresses, runtime traces or dumps."""
    stage = workspace / 'stage' / 'MP4-04E'
    stage.mkdir(parents=True, exist_ok=True)
    allowed = {'STARTUP_ATTEMPTED','PREPARATION_BLOCKED','STARTUP_PRECHECK_BLOCKED'}
    if result not in allowed:
        raise PipelineError('INVALID_RESULT')
    details = startup_details(startup or '')
    summary = ('MP4-04E launcher-managed progress and startup diagnostics: MP4-0.1.21\n'
               'game_material=PRIVATE_LOCAL_ONLY; normal_play=DISABLED\n'
               'result=' + result + '\n'
               'category=' + safe_category(detail) + '\n'
               + ''.join(k + '=' + v + '\n' for k,v in details.items()) +
               'boot_verified=NO; rendered_frame=NO\n'
               'NOTE: an attempted startup, even one that exits zero, is not a game boot.\n'
               'DO NOT UPLOAD: keys, packages, ExeFS, local DLLs, generated C, private logs.\n')
    tmp = stage / 'launch-update.pending'
    tmp.write_text(summary, encoding='ascii')
    os.replace(tmp, stage / 'launch-update.txt')


def run(selected, workspace, status_file):
    source = workspace / 'source'
    preview = workspace / 'preview'
    stage = workspace / 'stage' / 'MP4-04E'
    # MP4-ID1 note: historical diagnostic - the pre-ID1 preview\MP4ReCOMP\lasrecomp.exe install it was written for;
    # kept as it was (the current flow is Prepare, mp4_prepare.py, with mp4recomp.exe: mp4_host.py).
    if not (source / '.git').is_dir() or not (preview / 'MP4ReCOMP' / 'lasrecomp.exe').is_file():
        raise PipelineError('WORKSPACE_NOT_READY')
    if not str(status_file.resolve()).startswith(str(stage.resolve()) + os.sep):
        raise PipelineError('STATUS_OUTSIDE_STAGE')
    selected = private_is_valid(selected, source, preview)
    clang, make = make_env()
    status_write(status_file, 'SELECTING_FILES')
    if extracted(selected):
        private = selected
    elif extracted(selected / 'MP4ReCOMP-private'):
        # Older versions stored their compiled cache in the game directory.
        # Reuse it without moving, deleting or rewriting existing outputs.
        private = selected / 'MP4ReCOMP-private'
    else:
        xci, nsp, keys = select_packages(selected)
        # A separate workspace cache per game folder; no writes beside the dumps.
        private = workspace_cache_path(workspace, selected)
        if private.exists() or private.is_symlink():
            if not extracted(private):
                raise PipelineError('INCOMPLETE_WORKSPACE_CACHE')
        else:
            private.parent.mkdir(parents=True, exist_ok=True)
        extractor = preview / 'MP4ReCOMP' / 'tools' / 'mp4exefs.exe'
        if not extractor.is_file():
            raise PipelineError('EXEFS_EXTRACTOR_NOT_INSTALLED')
        status_write(status_file, 'EXTRACTING_EXEFS')
        if not extracted(private) and not run_private_tool(
                [extractor, '--extract', keys, xci, nsp, private],
                private.parent / 'MP4-04E-extract.private.log'):
            raise PipelineError('EXEFS_EXTRACTION_FAILED')
        if not extracted(private):
            raise PipelineError('EXEFS_EXTRACTION_INCOMPLETE')
    private = private_is_valid(private, source, preview)
    status_write(status_file, 'INPUT_READY')

    generated = private / 'MP4-02B-generated' / 'update' / 'first-run'
    if not generated.is_dir():
        status_write(status_file, 'GENERATING_CODE')
        report = stage / 'lift-update.txt'
        # Existing generator refuses to overwrite previous generated output.
        if report.exists():
            raise PipelineError('EXISTING_LIFT_REPORT_NO_GENERATION')
        if not run_private_tool([sys.executable, '-B', source / 'tools/mp4inspect/mp4_full_lift.py',
                                 private, '--release', 'update', '--report', report],
                                private / 'MP4-04E-lift.private.log', cwd=source):
            raise PipelineError('GENERATOR_FAILED')
    try:
        validate_generation(private)
    except Exception:
        raise PipelineError('GENERATED_CODE_NOT_VERIFIED') from None
    status_write(status_file, 'GENERATION_REUSED')

    if not library_ready(private, source, preview, make):
        units, _ = validate_generation(private)
        status_write(status_file, 'COMPILING_NATIVE', units_total=len(units) + 1)
        compiled = private / 'MP4-03A-built' / 'update' / 'lasgame-experimental.dll'
        if not compiled.is_file():
            report = stage / 'compile-update.txt'
            if report.exists():
                raise PipelineError('EXISTING_COMPILE_REPORT_NO_LIBRARY')
            if not run_private_tool([sys.executable, '-B', source / 'tools/mp4inspect/mp4_native_compile.py',
                                     private, '--source', source, '--report', report, '--clang', clang, '--jobs', '2'],
                                    private / 'MP4-04E-compile.private.log', cwd=source,
                                    compile_status=(status_file, len(units) + 1)):
                raise PipelineError('NATIVE_COMPILE_FAILED')
        status_write(status_file, 'LINKING_ABI')
        abi = stage / 'abi-update.txt'
        if abi.exists():
            raise PipelineError('EXISTING_ABI_REPORT_NO_LIBRARY')
        if not run_private_tool([sys.executable, '-B', source / 'tools/mp4inspect/mp4_native_abi.py',
                                 private, '--source', source, '--report', abi, '--clang', clang, '--make', make],
                                private / 'MP4-04E-abi.private.log', cwd=source):
            raise PipelineError('ABI_LINK_FAILED')
        if not library_ready(private, source, preview, make):
            raise PipelineError('ABI_VALIDATION_FAILED')
    status_write(status_file, 'NATIVE_LIBRARY_REUSED')

    # Do not start a second game in the launcher process. Existing 04B child
    # runs the actual nn::init::Start path and classifies crashes/Windows errors.
    status_write(status_file, 'TESTING_STARTUP')
    run_dir = stage / 'runs' / (time.strftime('%Y%m%dT%H%M%SZ',time.gmtime()) + '-' + str(os.getpid()))
    run_dir.mkdir(parents=True, exist_ok=False)
    report = run_dir / 'startup-update.txt'
    if not run_private_tool([sys.executable, '-B', source / 'tools/mp4inspect/mp4_startup_failure.py',
                             private, '--source', source, '--preview', preview, '--make', make, '--report', report],
                            private / 'MP4-04E-startup.private.log', cwd=source):
        raise PipelineError('STARTUP_PRECHECK_FAILED')
    result = report.read_text(encoding='utf-8', errors='replace')
    detail = startup_details(result)
    if detail['startup_result'] in ('PRECHECK_BLOCKED','STARTUP_NOT_REACHED','UNCLASSIFIED'):
        raise PipelineError('STARTUP_PRECHECK_BLOCKED')
    if detail['startup_result'] in ('STARTUP_FAILURE_CAPTURED', 'STARTUP_TIMEOUT_CAPTURED',
                                    'STARTUP_PROGRESS_INVALID'):
        status_write(status_file, 'STARTUP_CRASHED', detail['child_exit_category'])
        summary_write(workspace, 'STARTUP_ATTEMPTED', detail['child_exit_category'], result)
    else:
        status_write(status_file, 'STARTUP_FINISHED', 'NOT_BOOT_VERIFIED')
        summary_write(workspace, 'STARTUP_ATTEMPTED', 'NO_RENDERED_FRAME', result)
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--workspace', type=Path, required=True)
    ap.add_argument('--selected', type=Path, required=True)
    ap.add_argument('--status', type=Path, required=True)
    a = ap.parse_args()
    try:
        return run(a.selected, a.workspace.resolve(strict=True), a.status)
    except (PipelineError, OSError, ValueError) as e:
        # No game path, key, trace, executable bytes or stack trace in status.
        category = str(e) if isinstance(e, PipelineError) else 'INTERNAL_IO_ERROR'
        try:
            status_write(a.status, 'BLOCKED', category)
            summary_write(a.workspace, 'PREPARATION_BLOCKED', category)
        except (OSError, PipelineError): pass
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
