#!/usr/bin/env python3
"""MP4-02A: bounded, READ-ONLY local AArch64 lifter sampling and import census.

The only output is aggregate metadata and a few guest instruction addresses.
No generated C, code bytes, disassembly, keys, assets or symbol names are written.
This is NOT a full lift, build, verified guest layout, or playability test.
"""
import argparse
from collections import Counter
import contextlib
import io
import json
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from lifter import Lifter, Unsupported  # original generator's actual per-instruction lifter
from nso_report import parse_nso, lz4_decompress_block, InvalidNSO
from mp4_preflight import inspect as preflight_inspect, ProbeError

SUPPORTED_RELOCS = {257, 1025, 1026, 1027}
MODULES = ('main', 'sdk', 'subsdk0')


def load_segments(path):
    """Load only into process memory; bound and validate via the existing NSO parser."""
    verified = parse_nso(path)
    raw = path.read_bytes()
    flags = struct.unpack_from('<I', raw, 0xC)[0]
    image = bytearray(verified['image'])
    for i in range(3):
        file_off, memory_off, expected = struct.unpack_from('<III', raw, 0x10 + 16 * i)
        count = struct.unpack_from('<I', raw, 0x60 + 4 * i)[0] if flags & (1 << i) else expected
        if file_off + count > len(raw) or memory_off + expected > len(image):
            raise InvalidNSO('invalid segment span')
        part = raw[file_off:file_off + count]
        if flags & (1 << i):
            part = lz4_decompress_block(part, expected)
        if len(part) != expected:
            raise InvalidNSO('segment length mismatch')
        image[memory_off:memory_off + expected] = part
    return verified, image


def dyn_symbols(image):
    """Use DT_HASH + DT_SYMTAB/DT_STRTAB, returning names internally only."""
    mod0 = struct.unpack_from('<I', image, 4)[0]
    if bytes(image[mod0:mod0 + 4]) != b'MOD0':
        raise InvalidNSO('invalid MOD0')
    dyn_off = mod0 + struct.unpack_from('<i', image, mod0 + 4)[0]
    dynamic = {}
    for k in range(65536):
        offset = dyn_off + k * 16
        if offset < 0 or offset + 16 > len(image):
            raise InvalidNSO('invalid dynamic table')
        tag, value = struct.unpack_from('<QQ', image, offset)
        if tag == 0:
            break
        dynamic.setdefault(tag, value)
    else:
        raise InvalidNSO('unterminated dynamic table')
    if not all(x in dynamic for x in (4, 5, 6)):
        raise InvalidNSO('DT_HASH/symbol tables missing')
    symbol_count = struct.unpack_from('<I', image, dynamic[4] + 4)[0]
    if symbol_count > 500000:
        raise InvalidNSO('excessive symbol count')
    imports, exports = set(), set()
    for i in range(symbol_count):
        offset = dynamic[6] + i * 24
        if offset < 0 or offset + 24 > len(image):
            raise InvalidNSO('symbol table out of range')
        name_idx, info, _, section = struct.unpack_from('<IBBH', image, offset)
        if name_idx == 0:
            continue
        start = dynamic[5] + name_idx
        if start < 0 or start >= len(image):
            raise InvalidNSO('symbol string outside image')
        end = image.find(0, start, min(len(image), start + 8192))
        if end < 0:
            raise InvalidNSO('unterminated symbol string')
        name = bytes(image[start:end])  # never printed or persisted
        if section == 0:
            imports.add(name)
        else:
            exports.add(name)
    return imports, exports


def positions(total, maximum, span=16):
    """Deterministic, spatially distributed instruction windows (not complete coverage)."""
    assert total > 0 and maximum > 0
    if total <= maximum:
        return list(range(total))
    blocks = max(1, maximum // span)
    start_points = [((total - span) * i // max(1, blocks - 1)) for i in range(blocks)]
    selected = sorted({x for start in start_points for x in range(start, min(total, start + span))})
    return selected[:maximum]


def classify_unsupported(reason):
    """Collapse instruction-specific data; never copy raw opcode text to report."""
    s = str(reason).lower()
    if 'cas' in s:
        return 'CAS_CASP'
    if 'atomic' in s or 'exclusive' in s:
        return 'ATOMIC_OTHER'
    if 'system' in s or 'mrs ' in s or 'msr ' in s or 'pstate' in s:
        return 'SYSTEM_REGISTER'
    if 'reserved' in s:
        return 'RESERVED_ENCODING'
    if 'simd' in s or s.startswith('fp'):
        return 'SIMD_FP'
    if 'ldst' in s:
        return 'LOAD_STORE'
    if 'branch' in s:
        return 'BRANCH'
    if 'dp_' in s or 'dp2' in s or 'dp3' in s or 'logical' in s:
        return 'INTEGER_ALU'
    return 'OTHER'


def sample_text(image, verified, guest_base, maximum):
    text_off, text_size = verified['segments'][0][1], verified['segments'][0][2]
    if text_size % 4:
        raise InvalidNSO('text segment is not word aligned')
    count = text_size // 4
    addresses = positions(count, maximum)
    lifter = Lifter(guest_base, simd='c')
    kinds = Counter()
    unsupported = Counter()
    examples = {}
    for index in addresses:
        offset = text_off + 4 * index
        word = struct.unpack_from('<I', image, offset)[0]
        pc = guest_base + offset
        try:
            result = lifter.lift(word, pc)
            kinds[result.kind] += 1
        except Unsupported as exc:
            kind = classify_unsupported(exc)
            unsupported[kind] += 1
            examples.setdefault(kind, [])
            if len(examples[kind]) < 3:
                examples[kind].append(f'0x{pc:x}')
    return count, len(addresses), kinds, unsupported, examples


def run(root, release, maximum):
    if root.is_symlink() or any((root / r).is_symlink() for r in ('base', 'update')):
        raise ProbeError('private input must not be a symlink')
    with (HERE / 'build_registry.json').open(encoding='utf-8') as handle:
        registry = json.load(handle)
    # Run the already-accepted 01C preflight before reading a byte for lift sampling.
    with contextlib.redirect_stdout(io.StringIO()):
        preflight_inspect(root, registry)
    print(f'MP4-02A read-only bounded lift probe: MP4-0.1.7')
    print(f'version={release} program_family={registry["program_family"]} preflight=PASS')
    print(f'sampling=spatial_windows max_instructions_per_module={maximum} simd=portable_C')
    print('generated_code=none; execution=none; instruction_bytes=not_recorded')
    exports = {}
    imports = {}
    for name in MODULES:
        verified, image = load_segments(root / release / name)
        if verified['build'] != registry[release][name]:
            raise ProbeError(f'{release} {name} build ID differs after preflight')
        bad = set(verified['reloc']) - SUPPORTED_RELOCS
        if bad:
            raise ProbeError(f'{release} {name} unsupported relocation class')
        base = int(registry['runtime_module_bases'][name], 16)
        text_count, sample_count, kinds, unsupported, examples = sample_text(image, verified, base, maximum)
        incoming, outgoing = dyn_symbols(image)
        exports[name], imports[name] = outgoing, incoming
        print(f'module={name} build_id={verified["build"][:16]} text_instructions={text_count} '
              f'sampled_instructions={sample_count} fraction={sample_count/text_count:.6f}')
        print('  lifted_kinds=' + ','.join(f'{k}:{v}' for k, v in sorted(kinds.items())))
        print('  unsupported=' + (','.join(f'{k}:{v}' for k, v in sorted(unsupported.items())) or 'none_in_sample'))
        for key, addrs in sorted(examples.items()):
            print(f'  example_class={key} guest_addresses={" ".join(addrs)}')
        recognized = sample_count - sum(unsupported.values()) - kinds['trap']
        print(f'  recognized_nontrap={recognized} trap_or_padding={kinds["trap"]} unsupported_total={sum(unsupported.values())}')
        print(f'  indirect_branch_candidates={kinds["br"]} (jump tables not resolved in this bounded test)')
        print(f'  symbols_imported={len(incoming)} symbols_exported={len(outgoing)} '
              f'relocs={sum(verified["reloc"].values())}')
    for name in MODULES:
        other_exports = set().union(*(exports[m] for m in MODULES if m != name))
        matched = imports[name] & other_exports
        missing = imports[name] - other_exports
        print(f'cross_module={name} imports={len(imports[name])} matched_other_module={len(matched)} '
              f'not_matched_locally={len(missing)}')
    print('RESULT=PASS_BOUNDED_SAMPLE (not full-lift success)')
    print('LIMITATION: Sampling cannot establish full translation, exact function discovery, '
          'jump-table resolution, or correct guest module addresses.')
    print('NEXT: Use these counts to choose full-generator experiments and LIFT blockers.')


def main():
    parser = argparse.ArgumentParser(description='MP4 local, bounded instruction-lift sampling (metadata-only report)')
    parser.add_argument('local_private', type=Path, help='Parent folder containing base and update')
    parser.add_argument('--release', choices=('base', 'update'), default='update')
    parser.add_argument('--max-instructions', type=int, default=12000)
    args = parser.parse_args()
    if args.max_instructions < 256 or args.max_instructions > 50000:
        parser.error('--max-instructions must be between 256 and 50000')
    try:
        run(args.local_private, args.release, args.max_instructions)
    except (ProbeError, InvalidNSO, OSError, ValueError, KeyError, IndexError, struct.error, MemoryError) as exc:
        # Paths, symbols, instruction bytes and file content must not be echoed on errors.
        safe = str(exc) if isinstance(exc, ProbeError) else type(exc).__name__
        print('LIFT PROBE FAILED: ' + safe, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
