"""03F no-game fixtures use the actual tools/lifter.py C emitter."""
import tempfile
import unittest
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from lifter import Lifter
from mp4_arith_exec import (decode_op, classify_words, generated_shape_matches, locate,
                            parse_arith_child, public_report, ENTRY, RET, NOP, SEED_X0)

ADDRESS=0x7008000200
# AArch64 encodings for nonzero, register-only operations.
CASES={
    'ADD64':0x91000000 | (7<<10),
    'SUB64':0xD1000000 | (7<<10),
    'ADD32':0x11000000 | (7<<10),
    'SUB32':0x51000000 | (7<<10),
    'MOVZ64':0xD2800000 | (0x1234<<5),
    'MOVN64':0x92800000 | (0x1234<<5),
    'MOVZ32':0x52800000 | (0x1234<<5),
    'MOVN32':0x12800000 | (0x1234<<5),
    'MOVX1':0xAA0103E0,
    'MOVW1':0x2A0103E0,
}


def emitted(addr=ADDRESS, kind='ADD64', nop=False, wrong=False):
    op=CASES[kind]
    label=f'{addr:x}'
    lifter=Lifter(0,'c')
    at=addr+(4 if nop else 0)
    code=lifter.lift(op,at).code
    if wrong: code='c->x[0] = 2;'
    prefix=f'void f_{label}(Cpu *c) {{\n FN_ENTER(0x{label}ull);\nL_{label}:;\n'
    if nop:prefix+=f' /* hint */\n L_{at:x}:;\n'
    return (prefix+f' {code}\nL_{at+4:x}:;\nreturn;\n}}\n').encode('ascii')


def fill(root,which='sdk',chunk=0,kind='ADD64',nop=False,wrong=False):
    folder=root/'MP4-02B-generated'/'update'/'first-run'/which
    folder.mkdir(parents=True,exist_ok=True)
    (folder/(which+'_table.c')).write_text(
        f'const uint64_t {which}_fn_addrs[] = {{\n0x{ADDRESS:x}ull\n}};\n'
        f'const GuestFn {which}_fn_ptrs[] = {{\nf_{ADDRESS:x}\n}};\n',encoding='ascii')
    for n in range(chunk+1):
        payload=emitted(kind=kind,nop=nop,wrong=wrong) if n==chunk else b'int unused;\n'
        (folder/(which+f'_{n:03d}.c')).write_bytes(payload)

class Tests(unittest.TestCase):
    def test_decode_all_10_real_lifter_encodings(self):
        for kind,word in CASES.items():
            with self.subTest(kind=kind):
                self.assertEqual(decode_op(word)[0],kind)
                self.assertNotEqual(decode_op(word)[1],SEED_X0)
                data=emitted(kind=kind)
                self.assertEqual(generated_shape_matches(data,ENTRY.search(data),(word,RET)),(kind,decode_op(word)[1],0))
    def test_optional_nop_verified(self):
        data=emitted(nop=True)
        got=generated_shape_matches(data,ENTRY.search(data),(NOP,CASES['ADD64'],RET))
        self.assertEqual(got,('ADD64',decode_op(CASES['ADD64'])[1],1))
    def test_source_must_match_lifter(self):
        data=emitted(wrong=True)
        self.assertIsNone(generated_shape_matches(data,ENTRY.search(data),(CASES['ADD64'],RET)))
    def test_wrong_ret_blocked(self):
        data=emitted()
        self.assertIsNone(generated_shape_matches(data,ENTRY.search(data),(CASES['ADD64'],NOP)))
    def test_wrong_prefix_opcode_blocked(self):
        data=emitted()
        self.assertIsNone(generated_shape_matches(data,ENTRY.search(data),(NOP,RET,RET)))
    def test_no_memory_operand_allowed(self):
        self.assertIsNone(decode_op(0xF9400000)) # ldr x0, [x0]
    def test_no_unbounded_branch(self):
        self.assertIsNone(decode_op(0x14000001)) # b +4
    def test_no_zero_add(self):
        self.assertIsNone(decode_op(0x91000000))
    def test_mismatched_destination(self):
        self.assertIsNone(decode_op(CASES['ADD64']|1))
    def test_prefers_add_even_when_movz_seen_first(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t)
            fill(root,which='sdk',chunk=0,kind='MOVZ64')
            fill(root,which='subsdk0',chunk=0,kind='ADD32')
            got=locate(root,reader=lambda m,a:(CASES['MOVZ64'],RET) if m=='sdk' else (CASES['ADD32'],RET))
            self.assertEqual(got[0],'subsdk0')
            self.assertEqual(got[2],'ADD32')
    def test_scans_past_chunk_100(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t)
            fill(root,chunk=125,kind='SUB64')
            stats={}
            got=locate(root,stats,lambda m,a:(CASES['SUB64'],RET))
            self.assertEqual(got[2],'SUB64')
            self.assertEqual(stats['chunks_scanned'],126)
    def test_reject_generated_mismatch_even_with_matching_opcode(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t)
            fill(root,chunk=0,wrong=True)
            for mod in ('subsdk0','main'):fill(root,which=mod,wrong=True)
            from mp4_arith_exec import ArithError
            with self.assertRaises(ArithError):locate(root,reader=lambda m,a:(CASES['ADD64'],RET))
    def test_child_report_success(self):
        p=('result=ARITH_PASS\ncode=0\nnative_error=0\ntranslated_guest_calls=1\n'
           'cpu_expected_matched=1\nx0_changed=1\n')
        self.assertEqual(parse_arith_child(p)['result'],'ARITH_PASS')
    def test_child_report_false_success_blocked(self):
        from mp4_arith_exec import ArithError
        p=('result=ARITH_PASS\ncode=0\nnative_error=0\ntranslated_guest_calls=0\n'
           'cpu_expected_matched=1\nx0_changed=1\n')
        with self.assertRaises(ArithError):parse_arith_child(p)
    def test_public_report_does_not_leak_address(self):
        report=public_report('PRECHECK_BLOCKED','NO_ARITH_ENTRY',stats={'chunks_scanned':810})
        self.assertIn('chunks_scanned=810',report)
        self.assertNotIn(hex(ADDRESS),report)
    def test_launcher_version_matches_revision(self):
        source=Path(__file__).resolve().parents[2]/'runtime/ui/launcher.mm'
        data=source.read_text(encoding='utf-8')
        self.assertIn('#define LARECOMP_VERSION "MP4-0.1.16"',data)
        self.assertNotIn('#define LARECOMP_VERSION "MP4-0.1.14"',data)
    def test_normal_play_not_unlocked(self):
        root=Path(__file__).resolve().parents[2]
        s=(root/'runtime/ui/launcher.mm').read_text(encoding='utf-8')
        self.assertIn('MP4-0.1.16',s)
        self.assertIn('Game import and Play are disabled',s)
        # Child handler is before normal launcher initialisation.
        main=(root/'runtime/main.c').read_text(encoding='utf-8')
        self.assertLess(main.index('"--mp4-arith-child"'),main.index('plat_init();'))

if __name__=='__main__':unittest.main()
