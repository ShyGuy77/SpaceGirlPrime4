"""MP4 1.1.0 opt-in timing hooks: exact-word gated, original behavior when off.

Design/site reference: MIT metroid-prime-4-recomp at 7a148ef6d603a559ec598b55c675b587d55f5f61,
Copyright (c) 2026 Jeff Aigner. Its frame_rate.c credits MIT Valiantsin Dzerakh and
MacNativeGames contributors. Implementation is original; provenance/notices are
in docs/MP4ReCOMP_PERF2_Timing_Provenance.md.
"""
import struct

BUILD = '8275fbe1ec5191c2'


def _load_bits(gen, address, expected, vector, base_reg, offset, helper):
    actual = struct.unpack_from('<I', gen.nso.image, address - gen.base)[0]
    if actual != expected:
        raise ValueError(f'MP4 timing hook {address:#x}: {actual:#010x}, expected {expected:#010x}')
    return (f'{{ extern uint32_t {helper}(uint32_t); '
            f'uint64_t ea = c->x[{base_reg}] + {offset:#x}ull; '
            f'c->v[{vector}] = {helper}(LD32(ea)); }}'
            f' /* {address:#x}: MP4 opt-in timing; original bits when off */')


def _step(gen, address):
    return _load_bits(gen, address, 0xbd403260, 0, 19, 0x30, 'rt_mp4_realtime_step_bits')


def _tolerance(gen, address):
    return _load_bits(gen, address, 0xbd478122, 2, 9, 0x780, 'rt_mp4_realtime_tolerance_bits')


# Both replacements have exactly the original LDR's register/NZCV effects.
# Runtime helpers take only a scalar bit pattern, never Cpu*, and cannot read or
# clobber promoted guest GPRs. Keep existing flag fusion/register promotion.
_step.same_register_effects_as_original = True
_tolerance.same_register_effects_as_original = True


def patches(module, build, base):
    if module != 'main' or build.lower()[:16] != BUILD:
        return {}
    return {base + 0x236544: _step, base + 0x2a2538: _tolerance}
