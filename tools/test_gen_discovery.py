"""Unit tests for function-discovery guards in tools/gen.py (QA-001: ADRP+ADD clobber and ADR table-base)."""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import capstone
from gen import _adr_is_table_base, _adrp_pair_clobbered


# Encoded AArch64 instructions used by the discovery tests.
NOP = 0xD503201F
RET = 0xD65F03C0
B_PLUS16 = 0x14000004
BL_PLUS16 = 0x94000004
BR_X10 = 0xD61F0140
BR_X12 = 0xD61F0180
BR_X16 = 0xD61F0200
ADRP_X8 = 0x90000008
ADRP_X19 = 0x90000013
ADD_X8_X8_100 = 0x91040108
ADD_X0_X8_34 = 0x9100D100
ADD_X1_X8_40 = 0x91010101
ADD_X0_X19_34 = 0x9100D260
LDR_X8_X19_30 = 0xF9401A68
LDR_X1_X8_PRE = 0xF8410D01   # ldr x1, [x8, #0x10]! (writes back x8)
MOV_W8_W0 = 0x2A0003E8
MOV_X1_X0 = 0xAA0003E1
ADR_X10 = 0x1000008A
ADR_X0 = 0x10000080
LDRB_W11_X9_X8 = 0x3868692B
ADD_X10_X10_X11_LSL2 = 0x8B0B094A
ADD_X10_X10_W11_SXTB2 = 0x8B2B894A
ADD_X12_X10_X11_LSL2 = 0x8B0B094C
SUB_X10_X10_W11_UXTW2 = 0xCB2B494A
STR_X0_X19 = 0xF9000260


class GenDiscoveryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
        cls.md.detail = True

    def test_adrp_adjacent_add_is_valid(self):
        words = [ADRP_X8, ADD_X8_X8_100]
        self.assertFalse(_adrp_pair_clobbered(words, 0, 1, 8, self.md))

    def test_adrp_with_unrelated_instruction_is_valid(self):
        words = [ADRP_X8, MOV_X1_X0, NOP, ADD_X0_X8_34]
        self.assertFalse(_adrp_pair_clobbered(words, 0, 3, 8, self.md))

    def test_adrp_reused_without_clobber_is_valid(self):
        # `adrp x8, P; add x0, x8, #0x34; add x1, x8, #0x40` keeps x8 intact.
        words = [ADRP_X8, ADD_X0_X8_34, ADD_X1_X8_40]
        self.assertFalse(_adrp_pair_clobbered(words, 0, 1, 8, self.md))
        self.assertFalse(_adrp_pair_clobbered(words, 0, 2, 8, self.md))

    def test_qa001_clobbered_adrp_add_is_dropped(self):
        # Exact QA-001 failure class (main+0x54f034 -> main+0x54ec38):
        # adrp x8, P; add x8, x8, #a; ...; ldr x8, [x19, #0x30]; add x0, x8, #0x34
        words = [ADRP_X8, ADD_X8_X8_100, NOP, LDR_X8_X19_30, ADD_X0_X8_34]
        self.assertFalse(_adrp_pair_clobbered(words, 0, 1, 8, self.md))
        self.assertTrue(_adrp_pair_clobbered(words, 0, 4, 8, self.md))

    def test_adrp_32bit_subregister_write_clobbers(self):
        words = [ADRP_X8, MOV_W8_W0, ADD_X0_X8_34]
        self.assertTrue(_adrp_pair_clobbered(words, 0, 2, 8, self.md))

    def test_adrp_writeback_load_clobbers(self):
        words = [ADRP_X8, LDR_X1_X8_PRE, ADD_X0_X8_34]
        self.assertTrue(_adrp_pair_clobbered(words, 0, 2, 8, self.md))

    def test_adrp_across_call_clobbers_caller_saved_only(self):
        words_caller = [ADRP_X8, BL_PLUS16, ADD_X0_X8_34]
        self.assertTrue(_adrp_pair_clobbered(words_caller, 0, 2, 8, self.md))
        words_callee = [ADRP_X19, BL_PLUS16, ADD_X0_X19_34]
        self.assertFalse(_adrp_pair_clobbered(words_callee, 0, 2, 19, self.md))

    def test_adrp_across_unconditional_branch_or_padding_is_dropped(self):
        for barrier in (RET, B_PLUS16, BR_X10, 0x00000000):
            words = [ADRP_X8, barrier, ADD_X0_X8_34]
            self.assertTrue(_adrp_pair_clobbered(words, 0, 2, 8, self.md), hex(barrier))

    def test_adr_table_base_variants(self):
        # QA-001 switch form: adr x10; ldrb w11, [x9, x8]; add x10, x10, x11, lsl #2; br x10
        self.assertTrue(_adr_is_table_base([ADR_X10, LDRB_W11_X9_X8, ADD_X10_X10_X11_LSL2, BR_X10], 0))
        # Signed-byte extended-register table offset
        self.assertTrue(_adr_is_table_base([ADR_X10, LDRB_W11_X9_X8, ADD_X10_X10_W11_SXTB2, BR_X10], 0))
        # Different destination register for the ADD
        self.assertTrue(_adr_is_table_base([ADR_X10, LDRB_W11_X9_X8, ADD_X12_X10_X11_LSL2, BR_X12], 0))
        # Negative-offset SUB table
        self.assertTrue(_adr_is_table_base([ADR_X10, LDRB_W11_X9_X8, SUB_X10_X10_W11_UXTW2, BR_X10], 0))
        # Rescheduled br x10 up to 16 instructions away
        self.assertTrue(_adr_is_table_base([ADR_X10] + [NOP] * 15 + [BR_X10], 0))
        # Real callback address followed by an unrelated tail-call br x16 must NOT be suppressed
        self.assertFalse(_adr_is_table_base([ADR_X0, STR_X0_X19, NOP, BR_X16], 0))


if __name__ == '__main__':
    unittest.main()
