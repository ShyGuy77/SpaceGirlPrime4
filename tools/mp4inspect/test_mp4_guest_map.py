import json
from pathlib import Path
import tempfile
import unittest
from mp4_guest_map import (MapError, runtime_bases, safe_child_parse, compare_mapped_to_private,
                           report_text)

VALID = ('result=NSO_MAPPED_RELOCATED\nmodules=3\n'
         'main_bytes=33554432\nsdk_bytes=16777216\nsubsdk0_bytes=8388608\n'
         'main_symbols=450\nsdk_symbols=10000\nsubsdk0_symbols=2000\n'
         'guest_calls=0\n')

class GuestMapTests(unittest.TestCase):
    def test_good_child_report(self):
        self.assertEqual(safe_child_parse(VALID)['modules'],'3')

    def test_no_guest_executed(self):
        with self.assertRaises(MapError):safe_child_parse(VALID.replace('guest_calls=0','guest_calls=1'))

    def test_no_private_path_in_child(self):
        with self.assertRaises(MapError):safe_child_parse(VALID+'path=C:\\private\\keys\n')

    def test_duplicate_and_oversized_reports_rejected(self):
        for bad in (VALID+'main_bytes=1\n',VALID+'a'*3000):
            with self.assertRaises(MapError):safe_child_parse(bad)

    def test_missing_module_and_bogus_count(self):
        for bad in (VALID.replace('sdk_symbols=10000\n',''),VALID.replace('main_bytes=33554432','main_bytes=0')):
            with self.assertRaises(MapError):safe_child_parse(bad)

    def test_reference_layout_macro_checks(self):
        with tempfile.TemporaryDirectory() as d:
            src=Path(d); (src/'runtime').mkdir()
            (src/'runtime/rt.h').write_text('#define MAIN_BASE 0x7000000000ull\n#define SDK_BASE 0x7008000000ull\n#define SUBSDK0_BASE 0x700a000000ull\n')
            reg={'runtime_module_bases':{'main':'0x7000000000','sdk':'0x7008000000','subsdk0':'0x700a000000'}}
            self.assertEqual(runtime_bases(src,reg)['sdk'],0x7008000000)
            reg['runtime_module_bases']['sdk']='0x7009000000'
            with self.assertRaises(MapError):runtime_bases(src,reg)

    def test_mapped_meta_compare_detects_mismatch(self):
        parsed=safe_child_parse(VALID)
        expected={name:{'size':int(parsed[name+'_bytes']),'symbols':int(parsed[name+'_symbols'])} for name in ('main','sdk','subsdk0')}
        compare_mapped_to_private(parsed,expected)
        expected['sdk']['size']+=0x4000
        with self.assertRaises(MapError):compare_mapped_to_private(parsed,expected)

    def test_public_report_sanitization(self):
        s=report_text('CHILD_EXITED_NONZERO',{'loader':'CRASHED_OR_EXITED','child':'NONZERO'},'CHILD_NONZERO')
        self.assertIn('native_loader_mapping_and_relocations=CRASHED_OR_EXITED',s)
        self.assertIn('guest',s)
        self.assertNotIn('C:\\',s)
        self.assertNotIn('main_bytes=',s)

    def test_expected_child_guard(self):
        src=Path(__file__).resolve().parents[2]
        text=(src/'runtime/main.c').read_text(encoding='utf-8')
        self.assertIn('getenv("MP4_03D_MAP_CHILD")',text)
        self.assertIn('loader_load(argv[2]);',text)
        self.assertIn('guest_calls=0',text)
        self.assertIn('if (argc > 1 && !strcmp(argv[1], "--mp4-map-child"))',text)
        # The regular MP4 boot gate is untouched.
        addr=(src/'runtime/game_addresses.c').read_text(encoding='utf-8')
        self.assertIn('return false;\n}\nconst GameVersion *game_version(void)',addr)

    def test_report_stays_boot_blocked(self):
        r=report_text('MAP_RELOCATION_PASS_BOOT_BLOCKED',{'loader':'PASS'})
        self.assertIn('boot_gate=BLOCKED',r)
        self.assertIn('translated_guest_functions=NONE',r)

if __name__=='__main__':unittest.main()
