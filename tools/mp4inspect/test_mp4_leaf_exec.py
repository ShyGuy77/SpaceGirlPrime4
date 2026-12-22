"""MP4-03E: exact generator-shape tests (no game input)."""
import tempfile
import unittest
from pathlib import Path
from mp4_leaf_exec import (ENTRY, entry_kind, locate_leaf, LeafError, parse_child,
                           public_report, RET_OPCODE, NOP_OPCODE)

ADDR=0x7008000100
GOOD=('result=LEAF_RETURN_PASS\ncode=0\nnative_error=0\n'
      'translated_guest_calls=1\ncpu_state_preserved=1\n')

def shape(addr=ADDR, kind='RET', dead=False):
    a=format(addr,'x')
    head=f'void f_{a}(Cpu *c) {{\n    FN_ENTER(0x{a}ull);\nL_{a}:;\n'
    if kind=='RET':
        body='    return;\n'
    elif kind=='NOP_RET':
        body=f'    /* hint */\nL_{addr+4:x}:;\n    return;\n'
    elif kind=='MUTATE':
        body='    c->x[0] = 1;\n    return;\n'
    else: raise ValueError(kind)
    if dead:
        body+=f'L_{addr+4:x}:;\n c->x[9] = 5;\n'
    return head+body+'}\n'

def populate(root,module='sdk',chunk=19,kind='RET',dead=False,table_addr=ADDR):
    folder=root/'MP4-02B-generated'/'update'/'first-run'/module
    folder.mkdir(parents=True,exist_ok=True)
    (folder/(module+'_table.c')).write_text(
        f'const uint64_t {module}_fn_addrs[] = {{\n0x{table_addr:x}ull\n}};\n'
        f'const GuestFn {module}_fn_ptrs[] = {{\nf_{table_addr:x}\n}};\n',encoding='ascii')
    for i in range(chunk+1):
        source=('#include "cpu.h"\n' + (shape(kind=kind,dead=dead) if i==chunk else ''))
        (folder/(module+f'_{i:03d}.c')).write_text(source,encoding='ascii')

def remaining_modules(root):
    for module in ('main','subsdk0'):
        populate(root,module=module,chunk=0,kind='MUTATE')

class LeafTests(unittest.TestCase):
    def test_ret_generator_entry_with_label(self):
        code=shape().encode('ascii')
        m=ENTRY.search(code)
        self.assertIsNotNone(m)
        self.assertEqual(entry_kind(code,m),'RET')

    def test_no_need_for_final_brace_after_return(self):
        code=shape(dead=True).encode('ascii')
        self.assertEqual(entry_kind(code,ENTRY.search(code)),'RET')

    def test_nop_ret_real_generator_hint_shape(self):
        code=shape(kind='NOP_RET').encode('ascii')
        self.assertEqual(entry_kind(code,ENTRY.search(code)),'NOP_RET')

    def test_mutating_body_rejected(self):
        code=shape(kind='MUTATE').encode('ascii')
        self.assertIsNone(entry_kind(code,ENTRY.search(code)))

    def test_wrong_fn_enter_rejected(self):
        self.assertIsNone(ENTRY.search(shape().replace(f'0x{ADDR:x}ull',f'0x{ADDR+8:x}ull').encode()))

    def test_scan_past_old_sixteen_chunk_limit(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);populate(root,chunk=31)
            counts={}
            got=locate_leaf(root,counts,lambda mod,addr: (RET_OPCODE,))
            self.assertEqual(got,('sdk',ADDR,'RET'))
            self.assertEqual(counts['chunks_scanned'],32)
            self.assertEqual(counts['table_matched'],1)

    def test_scan_last_real_chunk_after_100(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);populate(root,chunk=131)
            counts={}
            self.assertEqual(locate_leaf(root,counts,lambda m,a: (RET_OPCODE,))[2],'RET')
            self.assertEqual(counts['chunks_scanned'],132)

    def test_nop_fallback_when_no_ret_candidate(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);populate(root,kind='NOP_RET',chunk=3);remaining_modules(root)
            self.assertEqual(locate_leaf(root,read_original=lambda m,a:(NOP_OPCODE,RET_OPCODE)),('sdk',ADDR,'NOP_RET'))

    def test_nop_wrong_guest_opcode_rejected(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);populate(root,kind='NOP_RET',chunk=0);remaining_modules(root)
            with self.assertRaises(LeafError):
                locate_leaf(root,read_original=lambda m,a:(0xD503205F,RET_OPCODE))

    def test_ret_wrong_guest_opcode_rejected(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);populate(root,chunk=0);remaining_modules(root)
            with self.assertRaises(LeafError):
                locate_leaf(root,read_original=lambda m,a:(0xD503201F,))

    def test_function_table_mismatch_rejected(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);populate(root,table_addr=ADDR+4,chunk=0);remaining_modules(root)
            with self.assertRaises(LeafError):
                locate_leaf(root,read_original=lambda m,a:(RET_OPCODE,))

    def test_reject_mismatched_table_pointer_and_address(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);populate(root,chunk=0);remaining_modules(root)
            f=root/'MP4-02B-generated'/'update'/'first-run'/'sdk'/'sdk_table.c'
            f.write_text(f.read_text().replace(f'f_{ADDR:x}', f'f_{ADDR+4:x}'))
            with self.assertRaises(LeafError):
                locate_leaf(root,read_original=lambda m,a:(RET_OPCODE,))

    def test_report_has_scan_counters_not_addresses(self):
        text=public_report('PRECHECK_BLOCKED','NO_SAFE_LEAF',stats={'chunks_scanned':810,'table_matched':0})
        self.assertIn('scan=ALL_GENERATED_CHUNKS',text)
        self.assertIn('chunks_scanned=810',text)
        self.assertNotIn('0x700',text)
        self.assertNotIn('C:\\',text)

    def test_child_strict_report(self):
        self.assertEqual(parse_child(GOOD)['code'],'0')
        with self.assertRaises(LeafError):parse_child(GOOD.replace('translated_guest_calls=1','translated_guest_calls=0'))
        with self.assertRaises(LeafError):parse_child(GOOD+'game_file=C:\\private\n')

    def test_expected_runtime_child_and_normal_boot_guard(self):
        source=Path(__file__).resolve().parents[2]
        main=(source/'runtime/main.c').read_text(encoding='utf-8')
        game=(source/'runtime/gamelib.c').read_text(encoding='utf-8')
        addresses=(source/'runtime/game_addresses.c').read_text(encoding='utf-8')
        self.assertIn('argc != 8',main)
        self.assertIn('getenv("MP4_03E_LEAF_CHILD")',main)
        self.assertIn('m->fns[lo](&c);',game)
        self.assertIn('original != 0xD65F03C0u',game)
        self.assertIn('0xD503201Fu',game)
        self.assertIn('return false;\n}\nconst GameVersion *game_version(void)',addresses)

if __name__=='__main__':unittest.main()
