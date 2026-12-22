#!/usr/bin/env python3
"""MP4-02C: local, metadata-only LIFT-001 diagnosis and generation determinism.

This file never writes code bytes, disassembly operands, raw generator exceptions,
source paths, symbols, or generated C to a shareable report. The only code bytes
examined are read locally from the user's already-extracted executable.
"""
import argparse
import contextlib
import io
import json
from pathlib import Path
import re
import shutil
import struct
import sys

from mp4_full_lift import (MODULES, TOOLS, LiftError, require_private_root,
                           run_one, file_manifest)
from mp4_lift_probe import load_segments
from mp4_preflight import ProbeError

# The project lifter lives one directory above this tool.
sys.path.insert(0, str(TOOLS))

SDK_SITE = 0x700862A7F0  # From the user's metadata-only MP4-02B report.
SAFE_MNEMONIC = re.compile(r'^[a-z][a-z0-9_.]{0,31}$')


def exception_code(reason):
    """Return fixed labels only; some lifter exceptions embed raw opcodes."""
    reason = str(reason).lower()
    if reason.startswith('ldst ') or reason == 'ldst':
        return 'UNHANDLED_LOAD_STORE_ENCODING'
    if 'cas / casp' in reason:
        return 'UNSUPPORTED_CAS_CASP'
    if 'atomic' in reason or 'pac' in reason:
        return 'ATOMIC_OR_POINTER_AUTHENTICATION'
    if 'pair' in reason:
        return 'UNSUPPORTED_PAIR_ENCODING'
    if 'reserved' in reason:
        return 'RESERVED_ENCODING'
    if 'simd' in reason or 'fp' in reason:
        return 'SIMD_OR_FP'
    return 'OTHER_UNSUPPORTED'


def triage_word(word, pc, base, decoder=None):
    """Lifter and optional Capstone inspect one word; never return word/operands."""
    from lifter import Lifter, Unsupported
    result = {'site': f'0x{pc:x}', 'lift_status': 'UNKNOWN',
              'reason_code': 'NONE', 'mnemonic': 'UNKNOWN'}
    try:
        instruction = Lifter(base, simd='c').lift(word, pc)
    except Unsupported as exc:
        result['lift_status'] = 'UNSUPPORTED'
        result['reason_code'] = exception_code(exc)
    else:
        result['lift_status'] = 'TRAP_FALLBACK' if instruction.kind == 'trap' else 'SUPPORTED'
    if decoder is None:
        import capstone  # local dependency; never sends a disassembly anywhere
        decoder = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_LITTLE_ENDIAN)
    # Disassemble locally to learn the mnemonic only, not operands or raw bytes.
    for insn in decoder.disasm(struct.pack('<I', word), pc, count=1):
        name = insn.mnemonic.lower()
        if SAFE_MNEMONIC.fullmatch(name):
            result['mnemonic'] = name
        break
    return result


def existing_summary(root, release, module, expected):
    path = root / 'MP4-02B-generated' / release / 'first-run' / module / 'diagnostic-summary.json'
    if path.is_symlink() or not path.is_file():
        raise LiftError('MP4-02B first-run summaries missing; preserve first-run and check the selected parent folder')
    d = json.loads(path.read_text(encoding='utf-8'))
    if (d.get('module') != module or d.get('build_id') != expected[:16] or
        d.get('full_generation') is not True or
        d.get('generated_functions') != d.get('discovered_functions') or
        d.get('instruction_sites_classified') != d.get('total_text_instructions')):
        raise LiftError('first-run summary is incomplete or belongs to a different executable')
    return d


def load_reports(root, release):
    with (Path(__file__).resolve().parent / 'build_registry.json').open(encoding='utf-8') as stream:
        registry = json.load(stream)
    reports = {name: existing_summary(root, release, name, registry[release][name]) for name in MODULES}
    return registry, reports


def triage_sdk(root, release, registry):
    sdk_base = int(registry['runtime_module_bases']['sdk'], 16)
    # The observed failing address belongs specifically to the update's sdk.
    if release != 'update':
        raise LiftError('LIFT-001 address is only established for the update build')
    verified, image = load_segments(root / release / 'sdk')
    if verified['build'] != registry[release]['sdk']:
        raise LiftError('sdk build ID differs from verified report')
    off = SDK_SITE - sdk_base
    name, text_off, text_size = verified['segments'][0]
    if name != 'text' or off < text_off or off + 4 > text_off + text_size or (off - text_off) % 4:
        raise LiftError('LIFT-001 site is outside the verified SDK text segment')
    word = struct.unpack_from('<I', image, off)[0]
    return triage_word(word, SDK_SITE, sdk_base)


def diagnostic_lines(release, reports, site):
    out = ['MP4-02C local instruction diagnosis: MP4-0.1.9',
           f'version={release}; source=verified MP4-02B first-run; game_execution=none',
           'generated_code=not_modified; executable_bytes=not_recorded; operands=not_recorded']
    for name in MODULES:
        data = reports[name]
        out.append(f'module={name} generated_functions={data["generated_functions"]} '
                   f'unsupported={data["unsupported_total"]} '
                   f'computed_branch_fallback={data["computed_br_all_labels_fallback"]} '
                   f'unique_fallback_sites={data.get("computed_branch_fallback_unique_sites", "unknown")}')
    if site is not None:
        out += [f'LIFT-001 module=sdk address={site["site"]} lift_status={site["lift_status"]}',
                f'  mnemonic={site["mnemonic"]} reason_code={site["reason_code"]}']
        site_status = 'LIFT_001_REQUIRES_IMPLEMENTATION' if site['lift_status'] != 'SUPPORTED' else 'LIFT_001_NOT_REPRODUCED'
    else:
        site_status = 'BASE_VERSION_ONLY_NO_TARGET_SITE'
    out += [f'RESULT={site_status}',
            'NOTE: computed-branch fallbacks require independent correctness checks; deterministic output is not equivalent to correct execution.',
            'NEXT: review mnemonic/reason before modifying the lifter; no guessed instruction semantics applied.',
            'DO NOT UPLOAD: private ExeFS, generator C, raw traces, or private logs.']
    return '\n'.join(out) + '\n'


def verify_lines(release, results, comparisons, failures):
    out = ['MP4-02C generated-output determinism: MP4-0.1.9',
           f'version={release}; source=MP4-02B first-run; destination=private 02C verification-run',
           'generated_code=PRIVATE_LOCAL_ONLY; game_execution=none; game_library_compile=none']
    for name in MODULES:
        if name in failures:
            out.append(f'module={name} result=GENERATOR_FAILED')
        elif name in results:
            data = results[name]['data']
            out.append(f'module={name} generated_functions={data["generated_functions"]} '
                       f'unsupported={data["unsupported_total"]} files_match={comparisons.get(name, False)}')
        else:
            out.append(f'module={name} result=NOT_RUN')
    full = len(comparisons) == len(MODULES) and all(comparisons.values()) and not failures
    out.append('determinism=' + ('MATCH' if full else 'INCOMPLETE_OR_MISMATCH'))
    remaining = sum(results[name]['data']['unsupported_total'] for name in results)
    out.append(f'known_unsupported_remaining={remaining}')
    out.append('RESULT=' + ('DETERMINISTIC_BUT_LIFT_BLOCKERS_REMAIN' if full and remaining else
                            'DETERMINISM_MATCH_REVIEW_FALLBACKS' if full else 'DETERMINISM_NOT_VERIFIED'))
    out += ['LIMITATION: determinism does not validate translation semantics, guest addresses, runtime, or compilation.',
            'DO NOT UPLOAD: local-private generated folders or generator-private.log.']
    return '\n'.join(out) + '\n', full


def write_report(path, contents):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        raise LiftError('existing report would be overwritten; preserve or rename it first')
    path.write_text(contents, encoding='utf-8')
    print(contents, end='', flush=True)


def run(root, release, report_path, verify):
    root = root.resolve(strict=True)
    repo = TOOLS.parent.resolve()
    if root == repo or repo in root.parents:
        raise LiftError('private inputs cannot be inside Git source')
    if report_path.exists():
        raise LiftError('existing report would be overwritten; preserve or rename it first')
    require_private_root(root)
    registry, reports = load_reports(root, release)
    if not verify:
        detail = triage_sdk(root, release, registry) if release == 'update' else None
        write_report(report_path, diagnostic_lines(release, reports, detail))
        return 0
    if shutil.disk_usage(root).free < 5 * 1024 ** 3:
        raise LiftError('less than 5 GiB free for a second private generation pass')
    base = root / 'MP4-02B-generated' / release / 'first-run'
    fresh = root / 'MP4-02C-generated' / release / 'verification-run'
    if fresh.exists():
        raise LiftError('verification output already exists; refusing to overwrite it')
    # Separate destination protects the known first-run from replacement.
    results, comparisons, failures = {}, {}, set()
    try:
        for name in MODULES:
            result = run_one(root, release, name, fresh / name, sys.executable)
            if result['status'] != 'ok':
                failures.add(name)
                break
            results[name] = result
            # Full input build ID and coverage must agree before comparing file hashes.
            if any(result['data'].get(k) != reports[name].get(k) for k in (
                'build_id', 'instruction_sites_classified', 'generated_functions',
                'unsupported_total', 'computed_br_all_labels_fallback', 'jump_tables_resolved')):
                comparisons[name] = False
                break
            original = file_manifest(base / name)
            comparisons[name] = bool(original) and original == file_manifest(fresh / name)
            print(f'[02C] {name}: deterministic files ' + ('MATCH' if comparisons[name] else 'MISMATCH'), flush=True)
    finally:
        contents, matched = verify_lines(release, results, comparisons, failures)
        write_report(report_path, contents)
    return 0 if matched else 1


def main():
    parser = argparse.ArgumentParser(description='MP4-02C metadata-only unsupported-instruction triage')
    parser.add_argument('local_private', type=Path, help='Parent containing base and update modules')
    parser.add_argument('--release', choices=('base', 'update'), default='update')
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--verify', action='store_true', help='Generate a separate second pass and compare output')
    args = parser.parse_args()
    try:
        return run(args.local_private, args.release, args.report, args.verify)
    except (LiftError, ProbeError, OSError, ValueError, KeyError, RuntimeError, ImportError) as exc:
        print(f'DIAGNOSTIC FAILED: {type(exc).__name__} (details remain local; no private bytes printed)', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
