#!/usr/bin/env python3
"""MP4-02B: run the actual full generator locally; report metadata only.

No game code, NSO, keys, extracted assets, or paths are printed in the shareable
report. Generated C, generator tracebacks, and per-module logs stay in private
folders on the user's machine. No game executable is compiled or launched.
"""
import argparse
import contextlib
import hashlib
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
MODULES = ('main', 'sdk', 'subsdk0')
from mp4_preflight import inspect, ProbeError
from mp4_lift_probe import load_segments, dyn_symbols


class LiftError(Exception):
    pass


def require_private_root(root, *, updated_only=False):
    if root.is_symlink() or not root.is_dir():
        raise LiftError('expected a real local-private parent folder')
    for release in (('update',) if updated_only else ('base', 'update')):
        folder = root / release
        if folder.is_symlink() or not folder.is_dir():
            raise LiftError('local-private must contain base and update directories')
        for name in MODULES:
            path = folder / name
            if path.is_symlink() or not path.is_file():
                raise LiftError('a required executable module is missing or redirected')
    # Existing validation gate checks version IDs, module inventory, relocations and NPDM.
    with (HERE / 'build_registry.json').open(encoding='utf-8') as file:
        registry = json.load(file)
    with contextlib.redirect_stdout(io.StringIO()):
        inspect(root, registry, updated_only=updated_only)
    return registry


def file_manifest(directory):
    """Hash only generated files; return file-name/hash pairs for determinism."""
    out = {}
    for file in sorted(directory.iterdir()):
        if not file.is_file() or file.is_symlink() or file.suffix not in ('.c', '.txt'):
            continue
        h = hashlib.sha256()
        with file.open('rb') as stream:
            for block in iter(lambda: stream.read(1 << 20), b''):
                h.update(block)
        out[file.name] = h.hexdigest()
    return out


def summarize(result, release, deterministic=None, cross=None):
    """Produce safe, concise user-sharable report lines from exact generator summaries."""
    lines = [f'MP4-02B full generator feasibility: MP4-0.1.8',
             f'version={release}; generator=tools/gen.py; simd=portable_C; limit=0',
             'generated_code=PRIVATE_LOCAL_ONLY; game_execution=none; game_library_compile=none']
    all_good = True
    for name in MODULES:
        row = result.get(name)
        if row is None:
            lines.append(f'module={name} result=NOT_RUN')
            all_good = False
            continue
        if row.get('status') != 'ok':
            lines.append(f'module={name} result=GENERATOR_FAILED; code_or_traceback=LOCAL_ONLY')
            all_good = False
            continue
        d = row['data']
        if not d['full_generation'] or d['generated_functions'] != d['discovered_functions']:
            raise LiftError('partial function generation cannot count as full')
        sites = d['instruction_sites_classified']
        total = d['total_text_instructions']
        lines.append(f'module={name} result=GENERATED build_id={d["build_id"]} functions={d["generated_functions"]} '
                     f'chunks={d["chunks"]} instruction_sites_classified={sites}/{total} '
                     f'unsupported={d["unsupported_total"]}')
        lines.append(f'  jump_tables_resolved={d["jump_tables_resolved"]} '
                     f'computed_branch_fallback={d["computed_br_all_labels_fallback"]} '
                     f'indirect_branch_dispatch={d["indirect_br_dispatch"]} '
                     f'discovery_rounds={d["discovery_rounds"]}')
        if d.get('computed_branch_fallback_examples'):
            lines.append('  fallback_example_addresses=' + ','.join(d['computed_branch_fallback_examples']))
        for cat, count in sorted(d['unsupported_classes'].items()):
            addresses = ','.join(d['unsupported_addresses'].get(cat, []))
            lines.append(f'  unsupported_class={cat} count={count} sample_addresses={addresses}')
        if d['unsupported_total'] or d['computed_br_all_labels_fallback']:
            all_good = False
    if cross:
        for module in MODULES:
            lines.append(f'cross_module={module} imports={cross[module][0]} matched_other_module={cross[module][1]} unmatched_locally={cross[module][2]}')
    if deterministic is not None:
        lines.append('determinism=' + ('MATCH' if deterministic else 'MISMATCH'))
        if not deterministic:
            all_good = False
    if any(row and row.get('status') != 'ok' for row in result.values()):
        status = 'GENERATOR_FAILURE'
    elif len(result) != len(MODULES):
        status = 'INCOMPLETE'
    elif deterministic is None:
        status = 'FIRST_PASS_COMPLETE_REVIEW_REQUIRED' if all_good else 'FIRST_PASS_WITH_BLOCKERS'
    else:
        status = 'PASS_FULL_GENERATION_DETERMINISTIC' if all_good else 'GENERATED_WITH_WARNINGS_OR_BLOCKERS'
    lines += [f'RESULT={status}',
              'LIMITATION: generated C alone does not prove linking, compilation, runtime, or correct guest module addresses.',
              'DO NOT UPLOAD: local-private generated folders or generator logs; share only stage/MP4-02B/lift-*.txt']
    return '\n'.join(lines) + '\n'


def run_one(root, release, module, output, python):
    if output.exists():
        raise LiftError('generated output folder already exists; choose a fresh run, do not overwrite')
    output.mkdir(parents=True, exist_ok=False)
    path = root / release / module
    registry = json.loads((HERE / 'build_registry.json').read_text(encoding='utf-8'))
    base = registry['runtime_module_bases'][module]
    summary = output / 'diagnostic-summary.json'
    private_log = output / 'generator-private.log'
    command = [python, '-B', str(TOOLS / 'gen.py'), module, str(path), base, str(output),
               '--simd', 'c', '--summary-json', str(summary)]
    print(f'[02B] {release}/{module}: running FULL generator on local private data...', flush=True)
    with private_log.open('w', encoding='utf-8', errors='replace') as log:
        p = subprocess.Popen(command, cwd=str(TOOLS), stdout=subprocess.DEVNULL,
                             stderr=subprocess.PIPE, text=True, errors='replace')
        for line in p.stderr:
            log.write(line)
            match = re.search(r'progress\s+(\d+)/(\d+)\s+files\s+(\d+)', line)
            if match:
                print(f'  {module}: {match.group(1)}/{match.group(2)} functions, {match.group(3)} files', flush=True)
        rc = p.wait()
    if rc != 0 or not summary.is_file():
        return {'status':'failed'}
    data = json.loads(summary.read_text(encoding='utf-8'))
    if data.get('module') != module or not data.get('full_generation'):
        raise LiftError('generator returned an incomplete or unexpected summary')
    return {'status':'ok','data':data}


def cross_module_census(root, release):
    exports, imports = {}, {}
    for module in MODULES:
        meta, memory = load_segments(root / release / module)
        incoming, outgoing = dyn_symbols(memory)
        imports[module], exports[module] = incoming, outgoing
    result = {}
    for module in MODULES:
        others = set().union(*(exports[m] for m in MODULES if m != module))
        result[module] = (len(imports[module]), len(imports[module] & others),
                          len(imports[module] - others))
    return result


def run(private_root, release, report_path, verify=False, out_dir=None, *, updated_only=False):
    root = private_root.resolve(strict=True)
    repository = TOOLS.parent.resolve()
    if root == repository or repository in root.parents:
        raise LiftError('private input must be outside the Git source tree')
    if updated_only and release != 'update':
        raise LiftError('updated input requires the update target')
    require_private_root(root, updated_only=updated_only)
    cross = cross_module_census(root, release)
    # Protect against runaway generation on a disk that is already nearly full.
    if shutil.disk_usage(root).free < 5 * 1024**3:
        raise LiftError('less than 5 GiB free for private generated code')
    if out_dir is not None:
        dest = Path(out_dir).resolve()
        if dest == repository or repository in dest.parents:
            raise LiftError('output folder must be outside the Git source tree')
        out_base = dest.parent
    else:
        out_base = root / 'MP4-02B-generated' / release
        dest = out_base / ('verification-run' if verify else 'first-run')
    if dest.exists():
        raise LiftError('this run already exists; preserve it and use a new private folder before retrying')
    if verify and not (out_base / 'first-run').is_dir():
        raise LiftError('first generator pass not found; run 02-FULL-LIFT first')
    results = {}
    deterministic = None
    try:
        for module in MODULES:
            results[module] = run_one(root, release, module, dest / module, sys.executable)
            if results[module]['status'] != 'ok':
                break
        if verify and len(results) == len(MODULES) and all(x['status'] == 'ok' for x in results.values()):
            deterministic = all(file_manifest(out_base / 'first-run' / m) == file_manifest(dest / m)
                                for m in MODULES)
    finally:
        text = summarize(results, release, deterministic, cross)
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_text(text, encoding='utf-8')
        print(text, end='')
    return 0 if len(results) == len(MODULES) and all(x['status'] == 'ok' for x in results.values()) \
        and (not verify or deterministic is True) else 1


def main():
    parser = argparse.ArgumentParser(description='MP4 full local generator feasibility, not game execution')
    parser.add_argument('local_private', type=Path, help='Parent folder containing both base and update')
    parser.add_argument('--release', choices=('base','update'), default='update')
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--verify-determinism', action='store_true')
    parser.add_argument('--updated-only', action='store_true')
    parser.add_argument('--out-dir', type=Path, default=None,
                        help='alternate output directory for generated module folders')
    args = parser.parse_args()
    try:
        return run(args.local_private, args.release, args.report, args.verify_determinism,
                   out_dir=args.out_dir, updated_only=args.updated_only)
    except (LiftError, ProbeError, OSError, ValueError, KeyError, RuntimeError) as exc:
        # Don't print paths, code bytes, raw generator errors, or generated output.
        print(f'FULL GENERATOR FAILED: {type(exc).__name__}: review local console and private logs', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
