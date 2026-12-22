"""Generate C for a whole NSO module.

Usage: gen.py <name> <nso> <base> <outdir> [--hle hle_symbols.txt] [--chunk N] [--simd asm|c]

--simd: FP/SIMD/CRC32 as AArch64 inline asm (default on arm64 hosts) or portable C (default elsewhere).
"""
import argparse
import json
import bisect
import os
import platform
import re
import struct
import sys
import time
from collections import Counter

import capstone
import unicorn as uc
from unicorn import arm64_const as A

import flagfuse
import regpromote
import mp4_timing_patches
from analyze import eh_frame_functions
from lifter import Insn, Lifter, Unsupported, bits, emit_asm_batch, hx, sext
from nso import Nso, R_AARCH64_RELATIVE

SCRATCH_MEM = 0x7300000000


def sext26(w):
    v = w & 0x03FFFFFF
    return v - 0x04000000 if v & 0x02000000 else v


def fname(a):
    return f'f_{a:x}'


def sanitize(sym):
    return 'hle_' + re.sub(r'[^A-Za-z0-9_]', '_', sym)


def _adr_is_table_base(words, adr_idx):
    """True if ADR at adr_idx anchors a jump table rather than materializing a standalone function address.

    Extended from LAS Recomp's ADR guard and metroid-prime-4-recomp recomp/gen.py (MIT): suppresses
    ADR targets followed within 16 instructions by `br x{rd}`, or within 8 instructions by a 64-bit
    shifted/extended-register ADD/SUB using x{rd} as its Rn base (`adr xA, L; ldrb wO, [..];
    add xB, xA, wO, sxtb/lsl #2`).
    """
    rd = words[adr_idx] & 31
    if rd == 31:
        return True
    br_rd = 0xD61F0000 | (rd << 5)
    n = len(words)
    for j in range(adr_idx + 1, min(adr_idx + 17, n)):
        w = words[j]
        if w == br_rd:
            return True
        if j <= adr_idx + 8 and ((w & 0xBF200000) == 0x8B000000 or (w & 0xBFE00000) == 0x8B200000):
            if ((w >> 5) & 31) == rd:
                return True
    return False


def _adrp_pair_clobbered(words, adrp_idx, add_idx, reg, md):
    """True if any instruction in (adrp_idx, add_idx) clobbers reg, breaks fallthrough, or is undecodable.

    Adapted from metroid-prime-4-recomp recomp/gen.py (MIT, Copyright (c) 2026 Jeff Aigner): an
    intervening write to the ADRP register (e.g. `adrp x8, P; add x8, x8, #a; ...; ldr x8, [x19, #0x30];
    add x0, x8, #0x34`) voids the pair. Without this check, a false boundary in the middle of a switch
    splits the function and strands jump-table targets outside the fragment (QA-001: main+0x54ec38).
    Also voids pairs separated by unconditional control flow, caller-saved clobber via BL/BLR, or
    undecodable padding words.
    """
    if add_idx <= adrp_idx + 1:
        return False
    names = {f'x{reg}', f'w{reg}'}
    span = words[adrp_idx + 1:add_idx]
    for w in span:
        if ((w & 0xFC000000) == 0x14000000 or                    # B
                (w & 0xFF00001E) == 0x5400000E or                # B.al / B.nv
                (w & 0xFFFFFC1F) in (0xD61F0000, 0xD65F0000) or  # BR / RET
                (w >> 16) == 0 or                                # UDF / zero padding
                (w & 0xFFE0001F) in (0xD4200000, 0xD4400000)):   # BRK / HLT
            return True
        if reg <= 18 and ((w & 0xFC000000) == 0x94000000 or (w & 0xFFFFFC1F) == 0xD63F0000):  # BL / BLR
            return True
    code = struct.pack(f'<{len(span)}I', *span)
    decoded = 0
    for ins in md.disasm(code, 0):
        decoded += 1
        _, written = ins.regs_access()
        if names & {ins.reg_name(x) for x in written}:
            return True
    return decoded != len(span)


class Module:
    def __init__(self, name, path, base, simd='asm'):
        self.name = name
        self.nso = Nso(path)
        self.base = base
        n = self.nso
        self.lo = base + n.text[0]
        self.hi = base + n.text[0] + n.text[1]
        self.words = struct.unpack(f'<{n.text[1] // 4}I', bytes(n.image[n.text[0]:n.text[0] + n.text[1]]))
        self.lifter = Lifter(base, simd)
        self.cache = {}
        self.stats = Counter()
        self.unsupported_classes = Counter()
        self.unsupported_examples = {}
        self.computed_fallback_sites = set()
        self.mu = None
        self.setjmp_stubs = self._import_stubs({'setjmp', '_setjmp'})

    def _import_stubs(self, names):
        """PLT stubs (adrp x16; ldr x17, [x16, #o]; add x16, x16, #o; br x17) whose GOT slot imports one of names."""
        n = self.nso
        slot = {self.base + off: n.syms[sym][0] for off, typ, sym, add in n.relocs
                if typ == 1026 and sym < len(n.syms) and n.syms[sym][0] in names}  # R_AARCH64_JUMP_SLOT
        stubs = set()
        if not slot:
            return stubs
        w = self.words
        for i in range(len(w) - 3):
            if (w[i] & 0x9F00001F) == 0x90000010 and (w[i + 1] & 0xFFC003FF) == 0xF9400211 and w[i + 3] == 0xD61F0220:
                pc = self.lo + i * 4
                imm = ((w[i] >> 5) & 0x7FFFF) << 2 | ((w[i] >> 29) & 3)
                if imm & (1 << 20):
                    imm -= 1 << 21
                got = (pc & ~0xFFF) + (imm << 12) + ((w[i + 1] >> 10) & 0xFFF) * 8
                if got in slot:
                    stubs.add(pc)
        return stubs

    def in_text(self, a):
        return self.lo <= a < self.hi and a % 4 == 0

    def word(self, a):
        return self.words[(a - self.lo) // 4]

    def lift(self, a):
        ins = self.cache.get(a)
        if ins is None:
            try:
                ins = self.lifter.lift(self.word(a), a)
            except Unsupported as e:
                self.stats['unsupported'] += 1
                # Record a class, not code bytes or the raw exception message.
                reason = str(e)
                category = 'cas_casp' if 'CAS' in reason else re.match(r'[A-Za-z_]+', reason).group(0).lower() if re.match(r'[A-Za-z_]+', reason) else 'other'
                self.unsupported_classes[category] += 1
                self.unsupported_examples.setdefault(category, [])
                if len(self.unsupported_examples[category]) < 3:
                    self.unsupported_examples[category].append(f'0x{a:x}')
                ins = Insn('trap', f'rt_udf(c, {hx(a)}); /* unsupported {category} */')
            self.cache[a] = ins
        return ins

    def boundaries(self):
        n, b = self.nso, self.base
        starts = set()
        for a in eh_frame_functions(n):
            starts.add(b + a)
        for name, info, shndx, value, size in n.syms:
            if shndx and (info & 0xF) == 2:
                starts.add(b + value)
        for off, typ, sym, add in n.relocs:
            if typ == R_AARCH64_RELATIVE:
                starts.add(b + add)
        starts = sorted(a for a in starts if self.in_text(a))
        return starts

    # ------------------------------------------------------------ jump tables

    def emu(self):
        if self.mu is None:
            mu = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
            n = self.nso
            mu.mem_map(self.base, len(n.image))
            mu.mem_write(self.base, bytes(n.image))
            mu.mem_map(SCRATCH_MEM, 0x100000)
            mu.reg_write(A.UC_ARM64_REG_CPACR_EL1, 0x300000)
            self.mu = mu
        return self.mu

    def jump_table(self, br_pc, entry, end):
        """Resolve `br xN` targets from a bounds-checked jump table, or None."""
        r = self._jump_table_fallthrough(br_pc, entry, end)
        if r is None:
            r = self._jump_table_taken(br_pc, entry, end)
        if r is None:
            r = self._jump_table_masked(br_pc, entry, end)
        return r

    def _jump_table_masked(self, br_pc, entry, end):
        """Form: and wIdx, wX, #(2^k - 1) ; <table lookup> ; add xN, xBase, xOff, lsl #2 ; br xN
        (no bounds check: the mask bounds the index; FP code may be scheduled in between)"""
        rn = bits(self.word(br_pc), 5, 5)
        a = br_pc - 4
        add = mask = None
        while a >= entry and br_pc - a <= 4 * 40:
            w = self.word(a)
            if self.lift(a).kind not in ('op', 'asm'):
                return None
            if add is None and (w & 0x7F200000) == 0x0B000000 and (w & 31) == rn:  # ADD/SUB (shifted reg)
                add = a
            elif add is not None and (w & 0x7F800000) == 0x12000000 and bits(w, 29, 2) == 0:  # AND (imm)
                sf, n, immr, imms = bits(w, 31, 1), bits(w, 22, 1), bits(w, 16, 6), bits(w, 10, 6)
                # a low mask of k ones: N == sf, immr == 0, imms == k - 1 (k <= 8, at most 256 cases)
                if n == sf and immr == 0 and imms < 8 and (sf or not imms & 0x20):
                    mask = a
                    break
            a -= 4
        if add is None or mask is None:
            return None
        w = self.word(mask)
        return self._emulate_table(br_pc, entry, end, mask + 4, w & 31, 1 << (bits(w, 10, 6) + 1), mask + 4)

    def _index_regs(self, start, at, idx):
        """The index register plus registers holding the same value in start..at: sources it was
        copied/masked from, and copies of those (the table lookup sometimes recomputes the index
        from another copy after the bounds check)."""
        def copy_src(w):
            if (w & 0x7F800000) == 0x12000000:  # AND (imm)
                return bits(w, 5, 5)
            if (w & 0x7FE0FFE0) == 0x2A0003E0:  # MOV (ORR with zr)
                return bits(w, 16, 5)
            if (w & 0x7F800000) in (0x53000000, 0x13000000):  # UBFM/SBFM (uxtb, uxth, sxtw...)
                return bits(w, 5, 5)
            return None
        regs = {idx}
        changed = True
        while changed:
            changed = False
            for a in range(start, at, 4):
                w = self.word(a)
                rd, src = w & 31, copy_src(w)
                if src is None or src >= 31 or rd >= 31:
                    continue
                for x, y in ((rd, src), (src, rd)):
                    if x in regs and y not in regs:
                        regs.add(y)
                        changed = True
        return sorted(regs)

    def _set_index(self, mu, regs, i):
        for r in regs:
            mu.reg_write(A.UC_ARM64_REG_X0 + r if r < 29 else A.UC_ARM64_REG_X29, i)

    def _emulate_table(self, br_pc, entry, end, start, idx, count, set_at):
        """Run start..br for each index value (set at address set_at), collect targets."""
        mu = self.emu()
        rn = bits(self.word(br_pc), 5, 5)

        def step_to(frm, to):
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        targets = []
        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if set_at != start and not step_to(start, set_at):
                    return None
                self._set_index(mu, [idx], i)
                if not step_to(set_at, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    def _jump_table_taken(self, br_pc, entry, end):
        """Form: cmp idx, #N ; b.ls/b.lo table ... table: <address math> ; br"""
        # start of the block holding the br
        s = br_pc
        while s - 4 >= entry and br_pc - (s - 4) <= 4 * 12 and self.lift(s - 4).kind in ('op', 'asm'):
            s -= 4
        for g in range(entry, end, 4):
            w = self.word(g)
            if (w & 0xFF000010) != 0x54000000 or bits(w, 0, 4) not in (9, 3):
                continue
            t = g + sext(bits(w, 5, 19), 19) * 4
            if t != s:
                continue
            cw = self.word(g - 4) if g - 4 >= entry else 0
            if (cw & 0x7F80001F) != 0x7100001F or bits(cw, 22, 1):
                continue
            limit = bits(cw, 10, 12)
            count = limit + 1 if bits(w, 0, 4) == 9 else limit
            if count <= 0 or count > 4096:
                continue
            return self._emulate_table(br_pc, entry, end, s, bits(cw, 5, 5), count, s)
        return None

    def _jump_table_fallthrough(self, br_pc, entry, end):
        rn = bits(self.word(br_pc), 5, 5)
        # find the guarding b.hi / b.hs and its cmp, scanning backwards
        a = br_pc - 4
        guard = cmp = None
        while a >= entry and br_pc - a <= 4 * 16:
            w = self.word(a)
            if (w & 0xFF000010) == 0x54000000 and bits(w, 0, 4) in (8, 2):
                guard = a
                break
            if self.lift(a).kind in ('b', 'bl', 'blr', 'br', 'ret', 'trap'):
                return None
            a -= 4
        if guard is None:
            return None
        a = guard - 4
        while a >= entry and guard - a <= 4 * 8:
            w = self.word(a)
            # SUBS (imm) with Rd = zr, i.e. CMP #imm
            if (w & 0x7F80001F) == 0x7100001F:
                cmp = a
                break
            if self.lift(a).kind != 'op':
                return None
            a -= 4
        if cmp is None:
            return None
        w = self.word(cmp)
        if bits(w, 22, 1):
            return None
        limit = bits(w, 10, 12)
        count = limit + 1 if bits(self.word(guard), 0, 4) == 8 else limit
        if count <= 0 or count > 4096:
            return None
        idx = bits(w, 5, 5)
        # window start: back from cmp to the first control-flow instruction
        start = cmp
        while start - 4 >= entry and cmp - (start - 4) <= 4 * 12 and self.lift(start - 4).kind in ('op', 'asm'):
            start -= 4
        idx_regs = self._index_regs(start, cmp, idx)
        mu = self.emu()
        targets = []

        def step_to(frm, to):
            # single-step: Unicorn's `until` is unreliable mid translation-block
            pc = frm
            for _ in range(64):
                if pc == to:
                    return True
                mu.emu_start(pc, 0, count=1)
                pc = mu.reg_read(A.UC_ARM64_REG_PC)
            return False

        try:
            for i in range(count):
                for r in range(29):
                    mu.reg_write(A.UC_ARM64_REG_X0 + r, SCRATCH_MEM + 0x80000)
                mu.reg_write(A.UC_ARM64_REG_SP, SCRATCH_MEM + 0x80000)
                # replay address materialization (ADRP/ADR/ADD-imm) from the function entry, so table
                # bases computed before loops or branches are known
                a2 = entry
                while a2 < start:
                    w2 = self.word(a2)
                    if (w2 & 0x1F000000) == 0x10000000 or (w2 & 0xFF800000) == 0x91000000:
                        mu.emu_start(a2, 0, count=1)
                    a2 += 4
                if not step_to(start, cmp):
                    return None
                self._set_index(mu, idx_regs, i)
                if not step_to(cmp, br_pc):
                    return None
                t = mu.reg_read(A.UC_ARM64_REG_X0 + rn if rn < 29 else
                                (A.UC_ARM64_REG_X29 if rn == 29 else A.UC_ARM64_REG_X30))
                if not (entry <= t < end) or t % 4:
                    return None
                targets.append(t)
        except uc.UcError:
            return None
        return sorted(set(targets))

    # ------------------------------------------------------------ functions

    def computed_target(self, br_pc, entry):
        """True if the br register comes from address arithmetic (a table) rather than a load."""
        rn = bits(self.word(br_pc), 5, 5)
        a = br_pc - 4
        while a >= entry and br_pc - a <= 4 * 16:
            w = self.word(a)
            if self.lift(a).kind not in ('op', 'asm'):
                return False
            if (w & 31) == rn:
                if (w & 0x1F000000) == 0x0B000000:  # ADD/SUB (shifted or extended register)
                    return True
                if (w & 0x9F000000) == 0x10000000:  # ADR
                    return True
                return False
            a -= 4
        return False

    def scan(self, entry, end):
        """Collect labels and external entries referenced by a function."""
        labels, ext, tables = {entry}, set(), {}
        terminated = False
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if ins.kind in ('b', 'bcond'):
                t = ins.target
                if entry <= t < end:
                    labels.add(t)
                elif self.in_text(t):
                    ext.add(t)
            elif ins.kind == 'bl':
                if self.in_text(ins.target):
                    ext.add(ins.target)
                if ins.target in self.setjmp_stubs and a + 4 < end:
                    labels.add(a + 4)  # a guest longjmp comes back here (rt_setjmp_site)
                    self.stats['setjmp_sites'] += 1
            elif ins.kind == 'br':
                jt = self.jump_table(a, entry, end)
                if jt:
                    tables[a] = jt
                    labels.update(jt)
                    self.stats['jumptables'] += 1
                elif self.computed_target(a, entry):
                    # unresolved table jump: allow jumping to any instruction of the function
                    tables[a] = 'all'
                    self.stats['br_all_labels'] += 1
                    self.computed_fallback_sites.add(a)
                else:
                    self.stats['br_dispatch'] += 1
            terminated = ins.kind in ('b', 'br', 'ret', 'trap')
        if not terminated and end < self.hi:
            ext.add(end)
        return labels, ext, tables

    def render_single(self, ins, a, jump, refs):
        """C for one lifted instruction (no batching); used for patch variants."""
        k = ins.kind
        if k == 'asm':
            return [emit_asm_batch([ins.asm])]
        if k in ('op', 'trap'):
            return [ins.code]
        if k == 'b':
            return [jump(ins.target)]
        if k == 'bcond':
            return [f'if ({ins.cond}) {{ {jump(ins.target)} }}']
        if k == 'bl':
            t = ins.target
            if self.in_text(t):
                refs.add(t)
                return [f'c->x[30] = {hx(a + 4)}; {fname(t)}(c);']
            return [f'c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);']
        if k == 'blr':
            return [f'c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);']
        if k == 'br':
            return [f'c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);']
        if k == 'ret':
            return ['return;']
        raise Unsupported(k)

    def emit_function(self, entry, end, labels, tables, hle):
        out = [f'void {fname(entry)}(Cpu *c) {{']
        if entry in hle:
            out.append(f'    {sanitize(hle[entry])}(c);')
            out.append('}')
            return out
        out.append(f'    FN_ENTER({hx(entry)});')
        batch = []
        refs = set()

        def flush():
            if batch:
                out.append('    ' + emit_asm_batch(batch))
                batch.clear()

        def jump(t):
            if entry <= t < end:
                return f'goto L_{t:x};'
            if not self.in_text(t):
                return f'c->pc = {hx(t)}; __attribute__((musttail)) return rt_dispatch(c);'
            refs.add(t)
            return f'__attribute__((musttail)) return {fname(t)}(c);'

        # Functions with jump tables also get the all-instruction fallback: a table whose emulation
        # missed some cases then still reaches the right instruction instead of aborting.
        all_labels = bool(tables)
        if all_labels:
            labels = set(range(entry, end, 4))
        rando_here = [a for a in range(entry, end, 4) if a - self.base in RANDO_CODE]
        if rando_here:
            labels = set(labels)
            for a in rando_here:
                for w in RANDO_CODE[a - self.base]:
                    v = self.lifter.lift(w, a)
                    if v.kind in ('b', 'bcond') and isinstance(v.target, int) and entry <= v.target < end:
                        labels.add(v.target)
        hooks_here = [a for a in range(entry, end, 4) if a in HOOKS]
        if hooks_here:  # (a hook's jump targets need their labels)
            labels = set(labels)
            for a in hooks_here:
                for t in HOOKS[a][1]:
                    if not entry <= t < end:
                        raise ValueError(f'hook {a:#x}: target {t:#x} is outside its function')
                    labels.add(t)
        # compare + branch pairs whose flags nothing else reads: one `if` (tools/flagfuse.py). Not where entries hide.
        fuse = {}
        opaque_patch = any(a in PATCHES and not getattr(PATCHES[a], 'same_register_effects_as_original', False)
                           for a in range(entry, end, 4))
        if not (all_labels or rando_here or hooks_here or opaque_patch):
            fuse = flagfuse.plan({a: self.lift(a) for a in range(entry, end, 4)}, entry, end, labels, tables)
            self.stats['flag_fused'] += len(fuse)
        last = None
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if a in labels:
                flush()
                out.append(f'L_{a:x}:;')
            if a in fuse:  # (a compare: its statement - with its branch's jump when next to it; a branch: its `if`,
                # or nothing when inside its compare's)
                flush()
                if fuse[a]:
                    t = ins.target if ins.kind == 'bcond' else self.lift(a + 4).target
                    out.append('    ' + fuse[a].replace('{JUMP}', jump(t) if '{JUMP}' in fuse[a] else ''))
                last = 'bcond' if ins.kind == 'bcond' or '{JUMP}' in fuse[a] else 'op'
                continue
            if a - self.base in RANDO_CODE:  # randomizer patch site: the active seed picks the instruction
                flush()
                out.append(f'    {{ extern uint32_t rando_word(uint64_t); uint32_t rw = rando_word({hx(a)});')
                first = True
                for w in RANDO_CODE[a - self.base]:
                    v = self.lifter.lift(w, a)
                    out.append(f'    {"if" if first else "else if"} (rw == {hx(w)}) {{ ' + ' '.join(self.render_single(v, a, jump, refs)) + ' }')
                    first = False
                out.append('    else { ' + ' '.join(self.render_single(ins, a, jump, refs)) + ' } }')
                last = 'op'
                continue
            if a in HOOKS:  # hook site (tools/patches.py HOOKS): the runtime decides, the instruction stays as it is
                flush()
                word, targets, _ = HOOKS[a]
                w = struct.unpack_from('<I', self.nso.image, a - self.base)[0]
                if w != word:
                    raise ValueError(f'hook {a:#x}: instruction {w:#010x}, expected {word:#010x}')
                body = ' '.join(self.render_single(ins, a, jump, refs))
                jumps = ' '.join(f'else if (h_ == {k + 2}) goto L_{t:x};' for k, t in enumerate(targets))
                out.append(f'    {{ int h_ = rt_hook(c, {hx(a)}); if (h_ == 0) {{ {body} }} {jumps} }}'
                           f'  /* {a:#x}: hook (runtime/hle/hooks.c) */')
                last = 'op'
                continue
            if a in PATCHES:  # hand-written replacement for one instruction (tools/patches.py)
                flush()
                out.append('    ' + PATCHES[a](self, a))
                last = 'op'
                continue
            k = ins.kind
            if k == 'asm':
                if len(batch) >= 24:
                    flush()
                batch.append(ins.asm)
                try:
                    emit_asm_batch(batch)
                except Unsupported:
                    batch.pop()
                    flush()
                    batch.append(ins.asm)
                last = k
                continue
            flush()
            if k == 'op' or k == 'trap':
                out.append('    ' + ins.code)
            elif k == 'b':
                out.append('    ' + jump(ins.target))
            elif k == 'bcond':
                out.append(f'    if ({ins.cond}) {{ {jump(ins.target)} }}')
            elif k == 'bl':
                t = ins.target
                if t in self.setjmp_stubs and a + 4 < end:
                    refs.add(t)
                    out.append(f'    c->x[30] = {hx(a + 4)}; if (setjmp(rt_setjmp_site(c, {hx(a + 4)})->host)) goto L_{a + 4:x}; '
                               f'{fname(t)}(c);')
                elif self.in_text(t):
                    refs.add(t)
                    out.append(f'    c->x[30] = {hx(a + 4)}; {fname(t)}(c);')
                else:
                    out.append(f'    c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);')
            elif k == 'blr':
                out.append(f'    c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);')
            elif k == 'br':
                jt = tables.get(a)
                if jt == 'all':
                    out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                if jt:
                    cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in jt)
                    out.append(f'    switch ({ins.target}) {{ {cases} default: break; }}')
                    out.append(f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                out.append(f'    c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);')
            elif k == 'ret':
                out.append('    return;')
            last = k
        flush()
        if last not in ('b', 'br', 'ret', 'trap'):
            out.append('    ' + jump(end) if end < self.hi else f'    rt_udf(c, {hx(end)});')
        if all_labels:
            out.append('L_dispatch:')
            cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in range(entry, end, 4))
            out.append(f'    switch (c->pc) {{ {cases} default: break; }}')
            out.append('    __attribute__((musttail)) return rt_dispatch(c);')
        out.append('}')
        self._refs = refs
        # x19..x28 as C locals (tools/regpromote.py): not where runtime code or a longjmp reaches the struct directly
        setjmp_site = any(self.lift(a).kind == 'bl' and self.lift(a).target in self.setjmp_stubs for a in range(entry, end, 4))
        if not (all_labels or rando_here or hooks_here or setjmp_site or opaque_patch):
            out = regpromote.promote(out)
            self.stats['reg_promoted'] += 1
        return out


# tools/patches.py, for Link's Awakening's main module only (its sites are main addresses): loaded in main() once the
# game version is known from the NSO's build ID (tools/game_addresses.py). Pokémon Legends Z-A: tools/za_patches.py.
HOOKS, PATCHES = {}, {}
# MP4-01B read-only source metadata, pinned; no other game's build IDs accepted.
with open(os.path.join(os.path.dirname(__file__), 'mp4inspect', 'build_registry.json'), encoding='utf-8') as _f:
    MP4_RELEASES = json.load(_f)
MP4_BUILDS = {v['main'][:16] for k,v in MP4_RELEASES.items() if k in ('base','update')}

RANDO_CODE = {}  # no inherited randomizer patches


def write_if_changed(path, text):
    """Leaves unchanged chunks untouched so make only recompiles what a patch affected."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, 'w') as f:
        f.write(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('name')
    ap.add_argument('nso')
    ap.add_argument('base', type=lambda s: int(s, 0))
    ap.add_argument('outdir')
    ap.add_argument('--hle')
    ap.add_argument('--chunk', type=int, default=1500)  # functions per file at most
    ap.add_argument('--chunk-bytes', type=int, default=1500000)  # and about this much C (even compile times)
    ap.add_argument('--big-fn', type=int, default=100000)  # bytes of C from which a function gets its own file
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--summary-json', help='Write metadata-only completed-generator report (local)')
    ap.add_argument('--simd', choices=('asm', 'c'),
                    default='asm' if platform.machine().lower() in ('arm64', 'aarch64') else 'c')
    args = ap.parse_args()

    if args.name not in MP4_RELEASES['modules']:
        sys.exit('MP4-01C: refusing unknown executable module')
    # Fail closed before lifting. The version is selected by full main build ID;
    # an unrelated SDK/subsdk module cannot silently join the generated library.
    main_id = Nso(os.path.join(os.path.dirname(args.nso), 'main')).build_id.lower().ljust(64, '0')
    release = next((v for k,v in MP4_RELEASES.items()
                    if k in ('base','update') and v['main'] == main_id), None)
    if release is None:
        sys.exit('MP4-01C: unknown main build ID; unsupported game version')
    expected_base = int(MP4_RELEASES['runtime_module_bases'][args.name], 16)
    if args.base != expected_base:
        sys.exit('MP4-01C: module address does not match the proposed MP4 map')
    t0 = time.time()
    m = Module(args.name, args.nso, args.base, args.simd)
    if m.nso.build_id.lower().ljust(64, '0') != release[args.name]:
        sys.exit('MP4-01C: mixed executable versions; refusing lift')
    global HOOKS, PATCHES
    # No per-title instruction or randomizer patches are inherited from LAS/ZA.
    PATCHES = mp4_timing_patches.patches(args.name, main_id, args.base)
    starts = m.boundaries()
    hle = {}
    if args.hle and os.path.exists(args.hle):
        want = {l.strip() for l in open(args.hle) if l.strip() and not l.startswith('#')}
        for name, info, shndx, value, size in m.nso.syms:
            if shndx and name in want:
                hle[args.base + value] = name

    # Partition text into functions; any branch/call target outside its function becomes a new
    # boundary (splitting the containing function) until a fixpoint is reached.
    start_set = set(starts)
    for i, w in enumerate(m.words):
        if (w & 0xFC000000) == 0x94000000:
            t = m.lo + i * 4 + sext26(w) * 4
            if m.in_text(t):
                start_set.add(t)
    # Code addresses materialized in registers (callbacks, vtables built at runtime): ADR, or
    # ADRP followed shortly by ADD on the same register (only if the register is not rewritten
    # in between; QA-001).
    adrp_md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    adrp_md.detail = True
    adrp_regs = {}
    for i, w in enumerate(m.words):
        pc = m.lo + i * 4
        if (w & 0x9F000000) == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            if m.in_text(pc + imm) and not _adr_is_table_base(m.words, i):
                start_set.add(pc + imm)
        elif (w & 0x9F000000) == 0x90000000:  # ADRP
            rd = w & 31
            if rd != 31:
                imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
                if imm & (1 << 20):
                    imm -= 1 << 21
                adrp_regs[rd] = ((pc & ~0xFFF) + (imm << 12), i)
        elif (w & 0xFFC00000) == 0x91000000:  # ADD (imm, 64-bit, no shift)
            rn = (w >> 5) & 31
            if rn != 31 and rn in adrp_regs:
                page, adrp_i = adrp_regs[rn]
                if i - adrp_i <= 8:
                    t = page + ((w >> 10) & 0xFFF)
                    if m.in_text(t):
                        if _adrp_pair_clobbered(m.words, adrp_i, i, rn, adrp_md):
                            m.stats['adrp_add_dropped'] += 1
                        else:
                            start_set.add(t)
    scanned = {}
    rounds = 0
    while True:
        rounds += 1
        order = sorted(start_set)
        new = set()
        for i, a in enumerate(order):
            end = order[i + 1] if i + 1 < len(order) else m.hi
            key = (a, end)
            if key not in scanned:
                scanned[key] = m.scan(a, end)
            new |= scanned[key][1] - start_set
        if not new:
            break
        start_set |= new
    entries = {}
    for i, a in enumerate(order):
        end = order[i + 1] if i + 1 < len(order) else m.hi
        labels, ext, tables = scanned[(a, end)]
        entries[a] = (end, labels, tables)
    print(f'{args.name}: {len(starts)} boundaries, {len(entries)} functions, {rounds} rounds, {dict(m.stats)}, '
          f'{time.time() - t0:.0f}s', file=sys.stderr)

    os.makedirs(args.outdir, exist_ok=True)
    order = sorted(entries)
    if args.limit:
        order = order[:args.limit]
    nchunks = 0
    ci = 0
    pending = None  # (address, lines, refs) of a big function that starts the next file
    while ci < len(order) or pending:
        body, refs, size, fns = [], set(), 0, []
        while (pending or ci < len(order)) and len(fns) < args.chunk and size < args.chunk_bytes:
            if pending:
                a, lines, r = pending
                pending = None
            else:
                a = order[ci]
                ci += 1
                end, labels, tables = entries[a]
                lines = m.emit_function(a, end, labels, tables, hle)
                r = getattr(m, '_refs', set())
                m._refs = set()
            n = sum(len(l) + 1 for l in lines)
            if n > args.big_fn and fns:  # (a big function gets a file of its own: they compile in parallel)
                pending = (a, lines, r)
                break
            body += lines
            size += n
            fns.append(a)
            refs |= r
            if n > args.big_fn:
                break
        path = os.path.join(args.outdir, f'{args.name}_{nchunks:03d}.c')
        text = ['#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else '')]
        text += [f'void {fname(r)}(Cpu *c);\n' for r in sorted(refs)]
        text += [f'void {sanitize(hle[a])}(Cpu *c);\n' for a in sorted(set(hle) & set(fns))]
        text += ['\n'.join(body), '\n']
        write_if_changed(path, ''.join(text))
        nchunks += 1
        # (the start screen's setup reads these for its progress bar: runtime/gamebuild.c)
        print(f'{args.name}: progress {ci}/{len(order)} files {nchunks}', file=sys.stderr, flush=True)
    for fn in os.listdir(args.outdir):  # an earlier run's extra chunks
        mm = re.fullmatch(re.escape(args.name) + r'_(\d{3})\.c', fn)
        if mm and int(mm.group(1)) >= nchunks:
            os.remove(os.path.join(args.outdir, fn))
    import io
    with io.StringIO() as f:
        f.write('#include "cpu.h"\n')
        for a in order:
            f.write(f'void {fname(a)}(Cpu *c);\n')
        f.write(f'const uint64_t {args.name}_fn_addrs[] = {{\n')
        f.write(',\n'.join(hx(a) for a in order))
        f.write('};\n')
        f.write(f'const GuestFn {args.name}_fn_ptrs[] = {{\n')
        f.write(',\n'.join(fname(a) for a in order))
        f.write('};\n')
        f.write(f'const uint64_t {args.name}_fn_count = {len(order)};\n')
        write_if_changed(os.path.join(args.outdir, f'{args.name}_table.c'), f.getvalue())
    if args.name == 'main':  # (what this code was generated from: the Makefile's game code library id, GAMELIB_BUILD_ID)
        # (the main program's own build ID: any game - Pokémon Z-A has no entry in game_addresses' table)
        write_if_changed(os.path.join(args.outdir, 'main_build_id.txt'), m.nso.build_id.upper() + '\n')
    elapsed = round(time.time() - t0, 3)
    if args.summary_json:
        # Only metadata in this report. Generated C and NSO inputs never leave the user machine.
        report = dict(module=args.name, build_id=m.nso.build_id.lower()[:16],
                      full_generation=(args.limit == 0), total_text_instructions=len(m.words),
                      instruction_sites_classified=len(m.cache), discovered_functions=len(entries),
                      generated_functions=len(order), chunks=nchunks, discovery_rounds=rounds,
                      initial_boundaries=len(starts), unsupported_total=m.stats['unsupported'],
                      unsupported_classes=dict(sorted(m.unsupported_classes.items())),
                      unsupported_addresses=dict(sorted(m.unsupported_examples.items())),
                      jump_tables_resolved=m.stats['jumptables'],
                      computed_br_all_labels_fallback=m.stats['br_all_labels'],
                      computed_branch_fallback_unique_sites=len(m.computed_fallback_sites),
                      computed_branch_fallback_examples=[f'0x{x:x}' for x in sorted(m.computed_fallback_sites)[:5]],
                      indirect_br_dispatch=m.stats['br_dispatch'],
                      adrp_add_pairs_dropped=m.stats['adrp_add_dropped'],
                      setjmp_sites=m.stats['setjmp_sites'], seconds=elapsed)
        output = os.path.abspath(args.summary_json)
        if not os.path.isdir(os.path.dirname(output)):
            os.makedirs(os.path.dirname(output), exist_ok=True)
        with open(output + '.part', 'w', encoding='utf-8') as stream:
            json.dump(report, stream, sort_keys=True, indent=2)
        os.replace(output + '.part', output)
    print(f'{args.name}: wrote {nchunks} chunks, {elapsed:.0f}s total', file=sys.stderr)


if __name__ == '__main__':
    main()
