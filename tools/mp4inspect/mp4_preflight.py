#!/usr/bin/env python3
"""MP4-01C: read-only executable compatibility preflight (metadata only).

No lift, game execution, modification or extracted code output. Needs the local
private/base and private/update ExeFS directories from MP4-01B.
"""
import argparse
import hashlib
import json
from pathlib import Path
import sys

from nso_report import parse_nso, InvalidNSO

HERE = Path(__file__).resolve().parent
REGISTRY = HERE / 'build_registry.json'
SUPPORTED_RELOCS = {257, 1025, 1026, 1027}
EXPECTED = {'main', 'main.npdm', 'rtld', 'sdk', 'subsdk0'}

class ProbeError(Exception):
    pass


def inspect(root, registry, *, updated_only=False):
    if registry['program_family'] != '010019A01E2F2000':
        raise ProbeError('registry title family is not the verified Switch 1 family')
    bases = {n: int(s, 16) for n, s in registry['runtime_module_bases'].items()}
    names = registry['modules']
    if names != ['main', 'sdk', 'subsdk0'] or sorted(bases) != sorted(names):
        raise ProbeError('unexpected three-module configuration')
    print('MP4-01C read-only module preflight: MP4-0.1.6')
    print('program_family=010019A01E2F2000; generated game code: none')
    for release in (('update',) if updated_only else ('base', 'update')):
        folder = root / release
        if not folder.is_dir() or folder.is_symlink():
            raise ProbeError('missing or redirected private ExeFS directory')
        actual = {p.name for p in folder.iterdir()}
        if actual != EXPECTED:
            raise ProbeError(f'{release} module inventory does not match verified MP4-01B layout')
        print(f'version={release} validated_modules=main,sdk,subsdk0; host_rtld=present')
        expected = registry[release]
        npdm = folder / 'main.npdm'
        if npdm.is_symlink() or npdm.stat().st_size != 1604:
            raise ProbeError(f'{release} NPDM has an unexpected size or link')
        npdm_hash = hashlib.sha256(npdm.read_bytes()).hexdigest()
        if npdm_hash != expected['npdm_sha256']:
            raise ProbeError(f'{release} main.npdm checksum does not match the inspected version')
        intervals = []
        for name in ('main', 'sdk', 'subsdk0', 'rtld'):
            p = folder / name
            if not p.is_file() or p.is_symlink():
                raise ProbeError(f'{release} missing or redirected NSO module')
            info = parse_nso(p)
            if info['build'] != expected[name]:
                raise ProbeError(f'{release} {name} build ID mismatch; refusing mixed versions')
            if info['hash_table'] != 'DT_HASH' or info['syms'] is None:
                raise ProbeError(f'{release} {name} lacks a supported symbol table')
            if info['filesize'] <= 0 or info['image'] <= 0 or info['image'] >= (1 << 31):
                raise ProbeError(f'{release} {name} has an unsupported memory size')
            bad = sorted(set(info['reloc']) - SUPPORTED_RELOCS)
            if bad:
                raise ProbeError(f'{release} {name} has unsupported relocation classes: {bad}')
            if name == 'main':
                libs = set(info['libs'])
                if libs != {'multimedia.nss', 'nnSdk.nss'}:
                    raise ProbeError(f'{release} main library dependencies changed; review required')
            if name != 'rtld':
                lo, hi = bases[name], bases[name] + info['image']
                intervals.append((lo, hi, name))
                print(f'  module={name} build_id={info["build"][:16]} memory_bytes={info["image"]} symbols={info["syms"]} '
                      f'relocs={sum(info["reloc"].values())} proposed_base=0x{lo:x}')
            else:
                print(f'  module=rtld build_id={info["build"][:16]} host_handled=yes')
        ordered = sorted(intervals)
        for (_, high, left), (low, _, right) in zip(ordered, ordered[1:]):
            if high > low:
                raise ProbeError(f'proposed guest mapping overlaps: {left}/{right}')
        print(f'  guest_layout=NO_OVERLAP_PROPOSED; npdm_verified=yes; version={release} PASS')
    print('RESULT=PASS_METADATA_PREFLIGHT')
    print('LIMITATION: guest bases are adapted from the Arceus reference, not yet verified by MP4 execution.')
    print('NEXT: MP4-02 lift feasibility and cross-module import/address tests. No game was launched.')


def main():
    ap = argparse.ArgumentParser(description='MP4 read-only local ExeFS metadata preflight')
    ap.add_argument('scratch_root', type=Path, help='Local MP4-01B private output containing base and update folders')
    args = ap.parse_args()
    try:
        with REGISTRY.open(encoding='utf-8') as f:
            registry = json.load(f)
        inspect(args.scratch_root, registry)
    except (ProbeError, InvalidNSO, OSError, KeyError, ValueError, MemoryError) as exc:
        # Don't include paths, code or confidential data in shareable diagnostics.
        msg = str(exc) if isinstance(exc, ProbeError) else type(exc).__name__
        print('PREFLIGHT FAILED: ' + msg, file=sys.stderr)
        return 1
    return 0

if __name__ == '__main__':
    raise SystemExit(main())
