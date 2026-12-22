#!/usr/bin/env python3
"""MP4-03D: isolated, real NSO guest-map and relocation readiness experiment.

The installed Windows runtime loads the user's own verified update NSOs in a
separate process. This does NOT call a translated guest function or install a
library. The only shareable artifact is a strict, metadata-only report.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from mp4_runtime_probe import verify_input, safe_file
from nso_report import parse_nso, InvalidNSO

MODULES = ('main', 'sdk', 'subsdk0')
EXPECTED_TYPES = {257, 1025, 1026, 1027}
class MapError(Exception):
    pass


def runtime_bases(source, registry):
    """Require the actual C macros to equal the lift/generation registry."""
    contents = (source/'runtime/rt.h').read_text(encoding='utf-8')
    result = {}
    for module in MODULES:
        symbol = {'main':'MAIN_BASE','sdk':'SDK_BASE','subsdk0':'SUBSDK0_BASE'}[module]
        values = re.findall(r'^\s*#define\s+' + symbol + r'\s+(0x[0-9a-fA-F]+)ull\b', contents, re.M)
        if len(values) != 1:
            raise MapError('RUNTIME_BASE_MACRO_UNAVAILABLE')
        base = int(values[0],16)
        if base != int(registry['runtime_module_bases'][module], 16):
            raise MapError('RUNTIME_AND_GENERATOR_BASE_MISMATCH')
        result[module] = base
    if len(set(result.values())) != 3:
        raise MapError('RUNTIME_BASES_DUPLICATED')
    return result


def precheck(private, source):
    main = verify_input(private, source)
    registry = json.loads((source/'tools/mp4inspect/build_registry.json').read_text(encoding='utf-8'))
    bases = runtime_bases(source, registry)
    details = {}
    regions = []
    for name in MODULES:
        meta = parse_nso(safe_file(private/'update'/name))
        if meta['build'] != registry['update'][name]:
            raise MapError('PRIVATE_MODULE_VERSION_MISMATCH')
        if meta['hash_table'] != 'DT_HASH' or meta['syms'] is None:
            raise MapError('SYMBOL_TABLE_UNSUPPORTED')
        invalid = set(meta['reloc']) - EXPECTED_TYPES
        if invalid:
            raise MapError('UNSUPPORTED_RELOCATION_TYPE')
        # loader.c allocates the data segment end + BSS rounded to 16 KiB.
        data = meta['segments'][2]
        expected_size = (data[1] + data[2] + meta['bss'] + 0x3fff) & ~0x3fff
        if expected_size < meta['image'] or expected_size > 0x20000000:
            raise MapError('UNSAFE_GUEST_IMAGE_SIZE')
        base = bases[name]
        if base < 0x7000000000 or base + expected_size > 0x7800000000:
            raise MapError('GUEST_IMAGE_OUTSIDE_RESERVED_WINDOW')
        details[name] = dict(size=expected_size, symbols=meta['syms'],
                             relocations=sum(meta['reloc'].values()))
        regions.append((base,base+expected_size))
    sorted_regions = sorted(regions)
    if any(left[1] > right[0] for left,right in zip(sorted_regions,sorted_regions[1:])):
        raise MapError('GUEST_MODULE_LAYOUT_OVERLAP')
    return main, details


def safe_child_parse(raw):
    if len(raw) > 2048 or not raw.endswith('\n'):
        raise MapError('CHILD_REPORT_BAD_LENGTH')
    expected = {'result','modules','guest_calls'} | {m+'_bytes' for m in MODULES} | {m+'_symbols' for m in MODULES}
    parts = {}
    for line in raw.splitlines():
        if line.count('=') != 1:
            raise MapError('CHILD_REPORT_BAD_FORMAT')
        key,value = line.split('=',1)
        if key in parts or key not in expected:
            raise MapError('CHILD_REPORT_UNEXPECTED_FIELD')
        if key == 'result':
            if value != 'NSO_MAPPED_RELOCATED':
                raise MapError('CHILD_REPORT_BAD_RESULT')
        elif not re.fullmatch(r'[0-9]{1,12}', value):
            raise MapError('CHILD_REPORT_BAD_NUMBER')
        parts[key] = value
    if set(parts) != expected or parts['modules'] != '3' or parts['guest_calls'] != '0':
        raise MapError('CHILD_REPORT_INCONSISTENT')
    for name in MODULES:
        if not 0 < int(parts[name+'_bytes']) <= 0x20000000 or not 0 < int(parts[name+'_symbols']) <= 10000000:
            raise MapError('CHILD_REPORT_BAD_MODULE')
    return parts


def compare_mapped_to_private(parsed, expected):
    for name in MODULES:
        if int(parsed[name+'_bytes']) != expected[name]['size']:
            raise MapError('MAPPED_IMAGE_SIZE_MISMATCH')
        if int(parsed[name+'_symbols']) != expected[name]['symbols']:
            raise MapError('MAPPED_SYMBOL_TABLE_MISMATCH')


def report_text(status, progress=None, error='none'):
    progress = progress or {}
    allowed = {'PASS','NOT_RUN','CRASHED_OR_EXITED','TIMED_OUT','CHILD_START_FAILED','REPORT_INVALID','MISMATCH'}
    loader = progress.get('loader','NOT_RUN')
    if loader not in allowed:
        loader = 'REPORT_INVALID'
    # error is only emitted from our own fixed allowlist, never a filename/exception message.
    allowed_err = {'none','PRIVATE_INPUT','REGISTRY_MISMATCH','LAYOUT_INVALID','RELOCATION_INVALID',
                   'MODULE_MISMATCH','CHILD_REPORT_INVALID','OUTPUT_EXISTS','WINDOWS_REQUIRED',
                   'PARENT_PRECHECK','CHILD_START_FAILED','CHILD_TIMEOUT','CHILD_NONZERO',
                   'CHILD_NO_REPORT','CHILD_MISMATCH','INTERNAL_ERROR'}
    if error not in allowed_err: error = 'INTERNAL_ERROR'
    lines=[
        'MP4-03D real Windows guest NSO mapping and relocation gate: MP4-0.1.14',
        'version=update_1.1.0; modules=main,sdk,subsdk0; rtld=host-handled',
        'execution=isolation_child; translated_guest_functions=NONE; DLL_load=none',
        'private_material=LOCAL_ONLY; installed_preview=UNCHANGED_BY_PROBE',
        'version_and_npdm='+progress.get('version','NOT_VERIFIED'),
        'runtime_vs_generator_bases='+progress.get('bases','NOT_VERIFIED'),
        'static_relocation_classes='+progress.get('relocs','NOT_VERIFIED'),
        'native_loader_mapping_and_relocations='+loader,
        'native_child_process='+progress.get('child','NOT_RUN'),
        'mapped_modules='+progress.get('modules','NOT_VERIFIED'),
        'boot_gate=BLOCKED_STG_1_COMPUTED_BRANCH_FALLBACK_239_AND_PROVISIONAL_BOOT_ADDRESSES',
        'result='+status,
        'error_category='+error,
        'LIMITATION: loader returned without calling guest code; this does not validate reloc values, memory safety during boot, function entry, HLE, GPU, or game execution.',
        'DO NOT UPLOAD: local-private images, child logs, DLL, code, keys, saves, or memory dumps.'
    ]
    return '\n'.join(lines)+'\n'


def run(private, source, preview, report):
    progress={}
    if sys.platform != 'win32':
        return report_text('PRECHECK_BLOCKED',progress,'WINDOWS_REQUIRED'),False
    if report.exists() or report.is_symlink():
        return report_text('PRECHECK_BLOCKED',progress,'OUTPUT_EXISTS'),False
    if any(p.is_symlink() for p in (private,source,preview)):
        return report_text('PRECHECK_BLOCKED',progress,'PRIVATE_INPUT'),False
    try:
        main, expected = precheck(private,source)
    except (MapError,InvalidNSO,ValueError,KeyError,OSError) as exc:
        if isinstance(exc,MapError):
            err = ('REGISTRY_MISMATCH' if 'BASE' in str(exc) else
                   'RELOCATION_INVALID' if 'RELOCATION' in str(exc) else 'LAYOUT_INVALID')
        elif isinstance(exc,InvalidNSO): err='PRIVATE_INPUT'
        else: err='PARENT_PRECHECK'
        return report_text('PRECHECK_BLOCKED',progress,err),False
    progress.update(version='PASS',bases='MATCHED',relocs='SUPPORTED_TYPES_ONLY')
    # MP4-ID1 note: historical diagnostic - the pre-ID1 preview\MP4ReCOMP\lasrecomp.exe install it was written for;
    # kept as it was (the current flow is Prepare, mp4_prepare.py, with mp4recomp.exe: mp4_host.py).
    exe = preview/'MP4ReCOMP/lasrecomp.exe'
    try:
        safe_file(exe)
    except (OSError,Exception):
        return report_text('PRECHECK_BLOCKED',progress,'PRIVATE_INPUT'),False
    output = private/'MP4-03D-map'/'update'
    if output.is_symlink():
        return report_text('PRECHECK_BLOCKED',progress,'PRIVATE_INPUT'),False
    output.mkdir(parents=True,exist_ok=True)
    child=output/'map-child.private.txt'
    logpath=output/'map-child.private.log'
    if child.exists() or child.is_symlink() or logpath.exists() or logpath.is_symlink():
        return report_text('PRECHECK_BLOCKED',progress,'OUTPUT_EXISTS'),False
    env=os.environ.copy()
    env['MP4_03D_MAP_CHILD']='1'
    for key in ('MP4_03C_PROBE_CHILD','LARECOMP_GAME_LIB','LARECOMP_REEXEC_FORCE','LARECOMP_SAMPLE','LARECOMP_INPUT'):
        env.pop(key,None)
    with logpath.open('wb') as log:
        try:
            proc = subprocess.run([str(exe),'--mp4-map-child',str(main.parent),str(child)],
                    env=env,cwd=str(preview/'MP4ReCOMP'),stdout=log,stderr=subprocess.STDOUT,
                    timeout=90,creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),check=False)
        except subprocess.TimeoutExpired:
            progress.update(child='TIMEOUT_90S',loader='TIMED_OUT')
            return report_text('CHILD_TIMEOUT',progress,'CHILD_TIMEOUT'),False
        except OSError:
            progress.update(child='START_FAILED',loader='CHILD_START_FAILED')
            return report_text('CHILD_START_FAILED',progress,'CHILD_START_FAILED'),False
    if proc.returncode != 0:
        progress.update(child='NONZERO',loader='CRASHED_OR_EXITED')
        return report_text('CHILD_EXITED_NONZERO',progress,'CHILD_NONZERO'),False
    progress['child']='EXITED_ZERO'
    if child.is_symlink() or not child.is_file():
        progress['loader']='REPORT_INVALID'
        return report_text('CHILD_NO_REPORT',progress,'CHILD_NO_REPORT'),False
    try:
        raw = child.read_text(encoding='ascii')
        parsed = safe_child_parse(raw)
        compare_mapped_to_private(parsed, expected)
    except (MapError,UnicodeError,OSError):
        progress['loader']='MISMATCH'
        return report_text('CHILD_REPORT_INVALID',progress,'CHILD_MISMATCH'),False
    progress.update(loader='PASS',modules='3_MAPPED_AND_RELOCATED')
    return report_text('MAP_RELOCATION_PASS_BOOT_BLOCKED',progress),True


def main_cli():
    a=argparse.ArgumentParser(description='MP4-03D isolated guest mapping + relocation, NO guest execution')
    a.add_argument('private',type=Path)
    a.add_argument('--source',type=Path,required=True)
    a.add_argument('--preview',type=Path,required=True)
    a.add_argument('--report',type=Path,required=True)
    args=a.parse_args()
    try:
        result,pass_gate=run(args.private.resolve(),args.source.resolve(),args.preview.resolve(),args.report)
    except Exception:
        result,pass_gate=report_text('INTERNAL_ERROR',error='INTERNAL_ERROR'),False
    if args.report.exists() or args.report.is_symlink():
        print('Previous 03D report exists; preserve it. No overwrite.')
        return 1
    args.report.parent.mkdir(parents=True,exist_ok=True)
    args.report.write_text(result,encoding='utf-8')
    print(result)
    return 0 if pass_gate else 1

if __name__ == '__main__':
    raise SystemExit(main_cli())
