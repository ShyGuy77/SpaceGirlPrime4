#!/usr/bin/env python3
"""MP4-02D: read-only, conservative static evidence audit for LIFT-001.

Examines the user's verified local SDK NSO, but emits ONLY instruction mnemonics,
counts, classifications, and known guest addresses. Does NOT alter generator C,
lifter semantics, modules, or any private data. No 'unreachable' conclusion is made.
"""
import argparse
from bisect import bisect_right
from collections import Counter, deque
import contextlib
import io
import json
from pathlib import Path
import re
import struct
import sys

from mp4_full_lift import MODULES, TOOLS, LiftError, require_private_root
from mp4_lift_probe import load_segments
from mp4_lift_triage import SDK_SITE, existing_summary, triage_word
from mp4_preflight import ProbeError

sys.path.insert(0, str(TOOLS))
from nso import Nso, R_AARCH64_RELATIVE

REGISTRY = Path(__file__).with_name('build_registry.json')
MAX_CFG_INSTRUCTIONS = 40000
SAFE_MNEMONIC = re.compile(r'^[a-z][a-z0-9_.]{0,31}$')


def signed_bits(value, count):
    sign = 1 << (count - 1)
    return (value ^ sign) - sign


def direct_edge(word, address):
    """Return (kind, target) for immediate branch classes; no operands leaked."""
    if (word & 0x7c000000) == 0x14000000:
        kind = 'call' if (word & 0x80000000) else 'jump'
        return kind, address + 4 * signed_bits(word & 0x03ffffff, 26)
    if (word & 0xff000010) == 0x54000000:
        return 'conditional', address + 4 * signed_bits((word >> 5) & 0x7ffff, 19)
    if (word & 0x7e000000) == 0x34000000:
        return 'conditional', address + 4 * signed_bits((word >> 5) & 0x7ffff, 19)
    if (word & 0x7e000000) == 0x36000000:
        return 'conditional', address + 4 * signed_bits((word >> 5) & 0x3fff, 14)
    return None


def is_indirect_terminal(word):
    # BR/RET/ERET have no statically known return/branch target.
    return ((word & 0xfffffc1f) in (0xd61f0000, 0xd65f0000)
            or word == 0xd69f03e0)


def is_indirect_branch(word):
    return (word & 0xfffffc1f) == 0xd61f0000


def inbound_refs(words, text_lo, target):
    """Scan entire SDK .text for DIRECT edges to a known site, not proof of reachability."""
    hits = Counter()
    for index, word in enumerate(words):
        edge = direct_edge(word, text_lo + index * 4)
        if edge is not None and edge[1] == target:
            hits[edge[0]] += 1
    return hits


def local_static_flow(words, text_lo, text_hi, target, anchors, budget=MAX_CFG_INSTRUCTIONS):
    """Bounded static exploration, with no assumptions about unknown indirect targets.

    A NOT_SEEN result is NOT proof that the address is unreachable. Only uses
    nearest prior trusted (but fallible) function-start anchors.
    """
    seeds = sorted(set(a for a in anchors if text_lo <= a <= target and (a - text_lo) % 4 == 0))
    if not seeds:
        return 'NO_ENTRY_ANCHOR', 0, 0
    seed = seeds[-1]
    if target - seed > 16384:
        return 'ANCHOR_TOO_DISTANT', 0, target - seed
    # No earlier-function traversal and no unconstrained whole-module crawl.
    high = min(text_hi, max(target + 256, seed + 2048))
    seen = set()
    queue = deque([seed])
    unknown_indirect = False
    while queue and len(seen) < budget:
        a = queue.popleft()
        if a in seen or a < seed or a >= high or (a - text_lo) % 4:
            continue
        seen.add(a)
        if a == target:
            return 'POSSIBLE_DIRECT_FLOW_TO_SITE', len(seen), target - seed
        word = words[(a - text_lo) // 4]
        edge = direct_edge(word, a)
        if edge:
            kind, dest = edge
            if kind != 'call':
                queue.append(dest)
            if kind != 'jump':
                queue.append(a + 4)
        elif is_indirect_terminal(word):
            if is_indirect_branch(word):
                unknown_indirect = True
        else:
            # Treat unknown encodings conservatively as fallthrough, not correctness.
            queue.append(a + 4)
    if queue:
        return 'BUDGET_EXHAUSTED', len(seen), target - seed
    if unknown_indirect:
        return 'INCONCLUSIVE_INDIRECT_PATHS', len(seen), target - seed
    return 'NOT_SEEN_IN_BOUNDED_DIRECT_FLOW', len(seen), target - seed


def nearest_prior_delta(starts, site):
    starts = sorted(set(starts))
    pos = bisect_right(starts, site)
    return site - starts[pos - 1] if pos else None


def local_context(words, text_lo, site, window=4):
    """Decode only mnemonics, not instruction bytes, operands or code listings."""
    import capstone
    decoder = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_LITTLE_ENDIAN)
    index = (site - text_lo) // 4
    names = []
    for i in range(max(0, index - window), min(len(words), index + window + 1)):
        insns = list(decoder.disasm(struct.pack('<I', words[i]), text_lo + i * 4, count=1))
        mnemonic = insns[0].mnemonic.lower() if insns else 'UNDECODED'
        if not SAFE_MNEMONIC.fullmatch(mnemonic) and mnemonic != 'UNDECODED':
            mnemonic = 'UNDECODED'
        names.append((i - index, mnemonic))
    return names


def summarize_fallback_samples(root, registry):
    """Validate up to five previously recorded fallback examples per module."""
    items = []
    total_events = total_unique = 0
    for name in MODULES:
        prev = existing_summary(root, 'update', name, registry['update'][name])
        total_events += int(prev['computed_br_all_labels_fallback'])
        total_unique += int(prev['computed_branch_fallback_unique_sites'])
        info, image = load_segments(root / 'update' / name)
        module_base = int(registry['runtime_module_bases'][name], 16)
        text_off, text_size = info['segments'][0][1:]
        lo, hi = module_base + text_off, module_base + text_off + text_size
        examples = prev.get('computed_branch_fallback_examples', [])[:5]
        if not isinstance(examples, list):
            raise LiftError('private generator summary uses an unexpected fallback format')
        checked = 0
        for example in examples:
            address = int(example, 16)
            if not lo <= address < hi or (address - lo) % 4:
                raise LiftError('fallback sample outside verified module text')
            word = struct.unpack_from('<I', image, text_off + address - lo)[0]
            if not is_indirect_branch(word):
                raise LiftError('fallback example is not an indirect BR instruction; audit requires review')
            checked += 1
        items.append((name, int(prev['computed_br_all_labels_fallback']),
                      int(prev['computed_branch_fallback_unique_sites']), checked))
    return total_events, total_unique, items


def audit(root):
    registry = require_private_root(root)
    # Existing 02B summaries must be complete and for the expected update build.
    for name in MODULES:
        existing_summary(root, 'update', name, registry['update'][name])
    module_path = root / 'update' / 'sdk'
    info, image = load_segments(module_path)
    if info['build'] != registry['update']['sdk']:
        raise LiftError('verified SDK build ID changed')
    base = int(registry['runtime_module_bases']['sdk'], 16)
    text_off, text_size = info['segments'][0][1:]
    text_lo, text_hi = base + text_off, base + text_off + text_size
    if not text_lo <= SDK_SITE < text_hi or (SDK_SITE - text_lo) % 4:
        raise LiftError('SDK target outside verified text segment')
    words = struct.unpack_from(f'<{text_size // 4}I', image, text_off)
    site = triage_word(words[(SDK_SITE - text_lo) // 4], SDK_SITE, base)
    if site['mnemonic'] != 'stg' or site['lift_status'] != 'UNSUPPORTED':
        raise LiftError('LIFT-001 no longer reproduces as unsupported STG; review source before continuing')
    # Use original generator's NSO loader for EH FDE, symbol, and relocation references.
    nso = Nso(str(module_path))
    if nso.build_id.lower() != info['build'].lower():
        raise LiftError('NSO loader build ID mismatch')
    try:
        from analyze import eh_frame_functions
        eh = [base + a for a in eh_frame_functions(nso) if text_lo <= base + a < text_hi]
        eh_status = 'AVAILABLE'
    except (ValueError, IndexError, struct.error):
        eh, eh_status = [], 'UNAVAILABLE'
    symbols = [base + value for _, kind, section, value, _ in nso.syms
               if section and (kind & 15) == 2 and text_lo <= base + value < text_hi]
    reloc_ptrs = sum(1 for _, kind, _, add in nso.relocs
                     if kind == R_AARCH64_RELATIVE and add == SDK_SITE - base)
    refs = inbound_refs(words, text_lo, SDK_SITE)
    cfg, visited, anchor_delta = local_static_flow(words, text_lo, text_hi, SDK_SITE, eh + symbols)
    before = words[(SDK_SITE - text_lo) // 4 - 1] if SDK_SITE > text_lo else None
    context = local_context(words, text_lo, SDK_SITE)
    fallbacks, unique, fallrows = summarize_fallback_samples(root, registry)
    return dict(site=site, eh_status=eh_status, eh_delta=nearest_prior_delta(eh, SDK_SITE),
                sym_delta=nearest_prior_delta(symbols, SDK_SITE), relative_ptrs=reloc_ptrs,
                direct_refs=refs, bounded_cfg=cfg, visited=visited, anchor_delta=anchor_delta,
                context=context, preceding_terminal=bool(before is not None and is_indirect_terminal(before)),
                fallback_events=fallbacks, fallback_unique=unique, fallback_rows=fallrows)


def safe_report(data):
    s = data['site']
    out = ['MP4-02D conservative LIFT-001 static audit: MP4-0.1.10',
           'version=update; module=sdk; source=verified private modules and 02B summaries',
           'generated_code=unchanged; game_execution=none; operands=not_recorded; bytes=not_recorded',
           f'LIFT-001 address={s["site"]} mnemonic={s["mnemonic"]} lifter={s["lift_status"]}',
           'AArch64_MTE_STG=INCOMPATIBLE_WITH_ORIGINAL_SWITCH_CPU; static classification requires independent evidence',
           f'direct_inbound_branches jump={data["direct_refs"]["jump"]} call={data["direct_refs"]["call"]} conditional={data["direct_refs"]["conditional"]}',
           f'data_relative_relocation_pointers_to_site={data["relative_ptrs"]}',
           f'eh_frame_index={data["eh_status"]} nearest_prior_start_distance_bytes={data["eh_delta"] if data["eh_delta"] is not None else "NONE"}',
           f'nearest_prior_exported_function_distance_bytes={data["sym_delta"] if data["sym_delta"] is not None else "NONE"}',
           f'preceding_instruction_is_indirect_terminator={str(data["preceding_terminal"]).lower()}',
           'local_mnemonics_near_target=' + ','.join(f'{o:+d}:{m}' for o,m in data['context']),
           f'bounded_direct_flow_result={data["bounded_cfg"]} sites_examined={data["visited"]} anchor_distance_bytes={data["anchor_delta"]}',
           f'computed_branch_fallback_events={data["fallback_events"]} unique_sites={data["fallback_unique"]}']
    for name, events, distinct, checked in data['fallback_rows']:
        out.append(f'fallback_module={name} events={events} unique_sites={distinct} private_examples_verified_as_BR={checked}')
    out += ['RESULT=EVIDENCE_COLLECTED_NO_SEMANTIC_PATCH',
            'LIMITATION: missing direct references or bounded flow is NOT proof of unreachable code; indirect targets and function discovery remain uncertain.',
            'NEXT: classify STG as true code or embedded data using this evidence before modifying the lifter. Do not replace STG with a NOP.',
            'DO NOT UPLOAD: local-private, generated C, raw logs, executable bytes, disassembly or keys.']
    return '\n'.join(out) + '\n'


def write_report(path, content):
    if path.exists() or path.is_symlink():
        raise LiftError('audit report already exists; preserve or rename it rather than overwrite')
    path.parent.mkdir(parents=True, exist_ok=True)
    # Exclusive create to avoid silent overwrite.
    with path.open('x', encoding='utf-8') as stream:
        stream.write(content)
    print(content, end='', flush=True)


def main():
    parser = argparse.ArgumentParser(description='MP4-02D local static audit, NO lifter or game edits')
    parser.add_argument('local_private', type=Path)
    parser.add_argument('--report', type=Path, required=True)
    args = parser.parse_args()
    try:
        root = args.local_private.resolve(strict=True)
        repo = TOOLS.parent.resolve()
        if root == repo or repo in root.parents:
            raise LiftError('private module inputs cannot be inside the source repository')
        if args.report.exists() or args.report.is_symlink():
            raise LiftError('report exists already, refusing overwrite')
        write_report(args.report, safe_report(audit(root)))
        return 0
    except (LiftError, ProbeError, OSError, ValueError, KeyError, IndexError, RuntimeError, ImportError, struct.error):
        print('AUDIT FAILED: verify the private parent and local inputs; no private exception or paths printed.', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
