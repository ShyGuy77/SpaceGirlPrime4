#!/usr/bin/env python3
"""MP4-03A: real local C->COFF->DLL compilation of user-owned generated code.

Outputs and compiler diagnostics stay under local-private. Shareable report contains
only phase names, counts and sanitized categories, never source, paths or compiler text.
The linked DLL is experimental, is not installed and is NEVER loaded by this tool.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor, wait, FIRST_COMPLETED
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

MODULES = ('main', 'sdk', 'subsdk0')
SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_TOOLS = SCRIPT_DIR.parent


class CompileError(Exception):
    pass


def sha(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        for part in iter(lambda: f.read(1 << 20), b''):
            h.update(part)
    return h.hexdigest()


def private_location(root, source):
    """Fail closed on symlinks or private material under the tracked source."""
    if root.is_symlink() or not root.is_dir():
        raise CompileError('INVALID_PRIVATE_PARENT')
    root, source = root.resolve(strict=True), source.resolve(strict=True)
    if root == source or source in root.parents:
        raise CompileError('PRIVATE_DATA_INSIDE_SOURCE')
    if (root / 'MP4-02B-generated').is_symlink():
        raise CompileError('SYMLINKED_PRIVATE_OUTPUT')
    for name in MODULES:
        p = root / 'MP4-02B-generated' / 'update' / 'first-run' / name
        if p.is_symlink() or not p.is_dir():
            raise CompileError('MISSING_GENERATED_MODULE')
    return root, source


def validate_generation(root):
    """Validate local metadata before invoking a compiler; no game bytes read."""
    registry = json.loads((SCRIPT_DIR / 'build_registry.json').read_text(encoding='utf-8'))
    units = []
    statuses = {}
    private = root / 'MP4-02B-generated' / 'update' / 'first-run'
    for name in MODULES:
        folder = private / name
        summary = folder / 'diagnostic-summary.json'
        if summary.is_symlink() or not summary.is_file():
            raise CompileError('MISSING_FULL_GENERATION_SUMMARY')
        info = json.loads(summary.read_text(encoding='utf-8'))
        expected = str(registry['update'][name]).lower()[:16]
        if info.get('module') != name or info.get('build_id', '').lower() != expected:
            raise CompileError('MODULE_VERSION_MISMATCH')
        if info.get('full_generation') is not True or info.get('generated_functions') != info.get('discovered_functions'):
            raise CompileError('NOT_A_FULL_GENERATOR_PASS')
        if info.get('instruction_sites_classified') != info.get('total_text_instructions'):
            raise CompileError('INCOMPLETE_INSTRUCTION_CLASSIFICATION')
        chunks = info.get('chunks')
        if not isinstance(chunks, int) or not 1 <= chunks <= 20000:
            raise CompileError('INVALID_CHUNK_COUNT')
        expected_files = [folder / f'{name}_{i:03d}.c' for i in range(chunks)] + [folder / f'{name}_table.c']
        actual = list(folder.glob('*.c'))
        if len(actual) != len(expected_files) or set(actual) != set(expected_files):
            raise CompileError('CHUNK_INVENTORY_MISMATCH')
        if any(p.is_symlink() or not p.is_file() for p in expected_files):
            raise CompileError('SYMLINK_OR_MISSING_GENERATED_C')
        units += [(name, path) for path in expected_files]
        statuses[name] = dict(chunks=chunks, unsupported=int(info.get('unsupported_total', -1)),
                              fallbacks=int(info.get('computed_br_all_labels_fallback', -1)))
    build_id = private / 'main' / 'main_build_id.txt'
    if build_id.is_symlink() or not build_id.is_file():
        raise CompileError('MAIN_BUILD_ID_MISSING')
    if not re.fullmatch(r'[0-9A-Fa-f]{16,80}', build_id.read_text(encoding='ascii').strip()):
        raise CompileError('MAIN_BUILD_ID_INVALID')
    return units, statuses


def categorize(raw, rc):
    text = raw.lower()
    if 'no such file or directory' in text or 'file not found' in text:
        return 'MISSING_INCLUDE_OR_FILE'
    if 'out of memory' in text or 'cannot allocate memory' in text or rc in (-9, 137):
        return 'RESOURCE_EXHAUSTION'
    if 'undeclared identifier' in text or 'undefined reference' in text or 'use of undeclared' in text:
        return 'UNDECLARED_IDENTIFIER'
    if 'conflicting types' in text or 'incompatible' in text:
        return 'TYPE_OR_ABI_MISMATCH'
    if 'unsupported' in text or 'unknown builtin' in text:
        return 'UNSUPPORTED_INTRINSIC_OR_TARGET'
    if 'error:' in text:
        return 'COMPILER_ERROR'
    return 'PROCESS_FAILURE'


def compiler_executable(provided):
    if provided:
        path = Path(provided)
        if not path.is_file():
            raise CompileError('CLANG_NOT_FOUND')
        return str(path)
    path = shutil.which('clang')
    if not path:
        raise CompileError('CLANG_NOT_FOUND')
    return path


def check_toolchain(cc):
    try:
        r = subprocess.run([cc, '--version'], capture_output=True, text=True, timeout=15)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise CompileError('CLANG_UNAVAILABLE') from e
    if r.returncode != 0 or 'clang' not in (r.stdout + r.stderr).lower():
        raise CompileError('INVALID_CLANG_TOOLCHAIN')
    return r.stdout.splitlines()[0] if r.stdout else 'clang'


def flags(source):
    return ['-O0', '-fno-strict-aliasing', '-Wno-return-type', '-Wno-unused-label',
            '-fvisibility=hidden', '-D_FILE_OFFSET_BITS=64', '-march=x86-64-v3',
            '-I' + str(source / 'runtime')]


def compile_single(cc, src, out, source, cfg_digest):
    out.parent.mkdir(parents=True, exist_ok=True)
    stamp = out.with_suffix('.stamp.json')
    log = out.with_suffix('.private.log')
    digest = sha(src)
    if out.is_file() and not out.is_symlink() and stamp.is_file():
        try:
            old = json.loads(stamp.read_text(encoding='utf-8'))
            if old == {'source_hash': digest, 'config': cfg_digest, 'object_hash': sha(out)}:
                return 'cached', ''
        except (ValueError, OSError, KeyError):
            pass
    stamp.unlink(missing_ok=True)
    temp = out.with_suffix('.o.part')
    temp.unlink(missing_ok=True)
    cmd = [cc, *flags(source), '-c', str(src), '-o', str(temp)]
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
        raw = (result.stdout or '') + (result.stderr or '')
        log.write_text(raw, encoding='utf-8', errors='replace')
        if result.returncode or not temp.is_file() or temp.stat().st_size == 0:
            temp.unlink(missing_ok=True)
            return 'error', categorize(raw, result.returncode)
        os.replace(temp, out)
        record = {'source_hash': digest, 'config': cfg_digest, 'object_hash': sha(out)}
        stamp.write_text(json.dumps(record, sort_keys=True) + '\n', encoding='utf-8')
        return 'compiled', ''
    except OSError:
        temp.unlink(missing_ok=True)
        return 'error', 'COMPILER_START_FAILED'


def response_quote(path):
    """One path per clang response-file line; handle spaces and embedded backslashes."""
    value = str(path).replace('\\', '/')
    if '\n' in value or '\r' in value or '"' in value:
        raise CompileError('UNSUPPORTED_PATH_FOR_LINK_RESPONSE')
    return '"' + value + '"'


def link_library(cc, objects, implib, output, private):
    if implib.is_symlink() or not implib.is_file():
        return 'IMPORT_LIBRARY_MISSING'
    resp = output.parent / 'link.private.rsp'
    resp.write_text('\n'.join(response_quote(p) for p in [*objects, implib]) + '\n', encoding='utf-8')
    output.parent.mkdir(parents=True, exist_ok=True)
    tmp = output.with_suffix('.dll.part')
    tmp.unlink(missing_ok=True)
    cmd = [cc, '-shared', '-fuse-ld=lld', '-o', str(tmp), '@' + str(resp)]
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    except OSError:
        return 'LINKER_START_FAILED'
    (output.parent / 'linker.private.log').write_text((result.stdout or '') + (result.stderr or ''), encoding='utf-8', errors='replace')
    if result.returncode != 0 or not tmp.is_file():
        tmp.unlink(missing_ok=True)
        return categorize((result.stdout or '') + (result.stderr or ''), result.returncode)
    # Check host PE DLL header before recording success. Never load/execute it.
    with tmp.open('rb') as file:
        head = file.read(4096)
    if len(head) < 256 or head[:2] != b'MZ':
        tmp.unlink(missing_ok=True)
        return 'NOT_PE_DLL'
    peoff = int.from_bytes(head[0x3c:0x40], 'little')
    if peoff + 24 > len(head) or head[peoff:peoff+4] != b'PE\0\0':
        tmp.unlink(missing_ok=True)
        return 'INVALID_PE_HEADER'
    os.replace(tmp, output)
    return 'LINKED'


def format_report(status, detail, module_stats, totals, unsupported, reasons, link_status):
    lines = ['MP4-03A first native game-library compilation attempt: MP4-0.1.11',
             'version=update; generated_source=PRIVATE_LOCAL_ONLY; compiler=clang; optimization=O0',
             'game_execution=none; library_load=none; preview_install=none; no_game_content_uploaded=true']
    for name in MODULES:
        row = module_stats.get(name, {})
        lines.append(f'module={name} planned_chunks={row.get("chunks", 0)} '
                     f'unsupported_lift={row.get("unsupported", "unknown")} '
                     f'computed_branch_fallback={row.get("fallbacks", "unknown")}')
    lines.append('objects_total={total} compiled={compiled} reused={cached} failed={failed} not_attempted={skipped}'.format(**totals))
    if reasons:
        lines.append('failure_categories=' + ','.join(f'{k}:{v}' for k,v in sorted(reasons.items())))
    lines.extend([f'link_status={link_status}', f'RESULT={status}',
                  'LIMITATION: LIFT-001 STG remains unsupported; compiled or linked does not mean bootable or runtime-correct.',
                  'DO NOT UPLOAD: private generated C, compiler logs, DLL/COFF objects, ExeFS, keys or saves.'])
    return '\n'.join(lines) + '\n'


def run(root, source, report, cc=None, jobs=2, limit=0):
    if report.is_symlink():
        raise CompileError('SYMLINKED_REPORT')
    if report.exists():
        raise CompileError('REPORT_ALREADY_EXISTS')
    root, source = private_location(root, source)
    if not (source / '.git').is_dir():
        raise CompileError('SOURCE_ROOT_NOT_VERIFIED')
    # Avoid placing shareable report or generated artifacts into Git.
    if source in report.resolve().parents:
        raise CompileError('REPORT_INSIDE_SOURCE')
    units, statuses = validate_generation(root)
    if shutil.disk_usage(root).free < 5 * 1024 ** 3:
        raise CompileError('INSUFFICIENT_FREE_DISK_SPACE')
    cc = compiler_executable(cc)
    check_toolchain(cc)
    output = root / 'MP4-03A-built' / 'update'
    if output.is_symlink():
        raise CompileError('SYMLINKED_COMPILATION_OUTPUT')
    output.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256((sha(source / 'runtime/cpu.h') + sha(source / 'runtime/simd.h') +
                             sha(source / 'runtime/simd_fp.h') + '\0'.join(flags(source)) +
                             cc).encode('utf-8')).hexdigest()
    # Minimal main pass: compile actual generated chunks, then optionally expand to all.
    if limit:
        selected = []
        for name in MODULES:
            selected.extend([(n,p) for n,p in units if n == name][:limit])
    else:
        selected = units
    planned = [(name, p, output / 'obj' / name / (p.stem + '.o')) for name,p in selected]
    # Add an actual three-module entry table only when full coverage is requested.
    if not limit:
        planned.append(('entry', source / 'tools/gamelib_entry.c', output / 'obj' / 'entry.o'))
    totals = dict(total=len(planned), compiled=0, cached=0, failed=0, skipped=0)
    errors = {}
    objects = []
    completed = 0
    max_errors = 4
    print(f'[03A] Native compile requested: {len(planned)} real C translation units, jobs={jobs}.', flush=True)
    start = time.monotonic()
    running = {}
    cursor = 0
    with ThreadPoolExecutor(max_workers=jobs) as executor:
        while cursor < len(planned) or running:
            while cursor < len(planned) and len(running) < jobs and totals['failed'] < max_errors:
                name, path, obj = planned[cursor]
                cursor += 1
                future = executor.submit(compile_single, cc, path, obj, source, digest)
                running[future] = (name, path, obj)
            if not running:
                break
            done, _ = wait(running, return_when=FIRST_COMPLETED)
            for future in done:
                name, path, obj = running.pop(future)
                state, why = future.result()
                completed += 1
                if state == 'error':
                    totals['failed'] += 1
                    errors[why] = errors.get(why, 0) + 1
                    print(f'[03A] {name}: compiler blocker ({why}), details kept private.', flush=True)
                else:
                    totals[state] += 1
                    objects.append(obj)
                if completed % 15 == 0 or totals['failed']:
                    print(f'[03A] {completed}/{len(planned)} units processed; {totals["failed"]} failed.', flush=True)
    totals['skipped'] = len(planned) - completed
    linked = 'NOT_ATTEMPTED'
    if limit:
        result = 'SMOKE_COMPILED' if not totals['failed'] else 'COMPILER_BLOCKERS'
    elif totals['failed']:
        result = 'COMPILER_BLOCKERS'
    elif totals['skipped']:
        result = 'COMPILATION_INCOMPLETE'
    else:
        lib = output / 'lasgame-experimental.dll'
        from mp4_host import implib_path
        implib = implib_path(source)
        linked = link_library(cc, objects, implib, lib, output)
        result = 'LINKED_EXPERIMENTAL_NOT_BOOT_VERIFIED' if linked == 'LINKED' else 'LINKER_BLOCKER'
    report.parent.mkdir(parents=True, exist_ok=True)
    report.write_text(format_report(result, '', statuses, totals, 1, errors, linked), encoding='utf-8')
    print('[03A] ' + result + f'; {int(time.monotonic()-start)}s elapsed.', flush=True)
    print('[03A] Share ONLY stage/MP4-03A/compile-update.txt. Keep native objects and logs private.', flush=True)
    return 0 if result in ('SMOKE_COMPILED', 'LINKED_EXPERIMENTAL_NOT_BOOT_VERIFIED') else 1


def main():
    p = argparse.ArgumentParser(description='Compile user-generated native Windows game library privately')
    p.add_argument('local_private', type=Path)
    p.add_argument('--source', required=True, type=Path)
    p.add_argument('--report', required=True, type=Path)
    p.add_argument('--clang', default='')
    p.add_argument('--jobs', type=int, default=2)
    p.add_argument('--smoke-per-module', type=int, default=0)
    a = p.parse_args()
    if not 1 <= a.jobs <= 4 or not 0 <= a.smoke_per_module <= 8:
        p.error('jobs must be 1..4 and smoke-per-module must be 0..8')
    try:
        return run(a.local_private, a.source, a.report, a.clang, a.jobs, a.smoke_per_module)
    except (CompileError, OSError, ValueError, KeyError, json.JSONDecodeError) as err:
        # No private paths, compiler output, source snippets or compiler logs in console.
        category = str(err) if isinstance(err, CompileError) else 'INVALID_PRIVATE_METADATA_OR_IO'
        print('[03A] SAFE PREFLIGHT FAILURE: ' + category, file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
