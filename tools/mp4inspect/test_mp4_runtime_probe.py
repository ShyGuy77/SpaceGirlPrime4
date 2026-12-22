import json
from pathlib import Path
import tempfile
import unittest
from mp4_runtime_probe import verify_input, safe_child_parse, render, ProbeError


class RuntimeProbeTests(unittest.TestCase):
    def test_verified_full_build_ids(self):
        with tempfile.TemporaryDirectory() as d:
            root=Path(d); src=root/'source'; private=root/'private'; (src/'tools/mp4inspect').mkdir(parents=True)
            update=private/'update';update.mkdir(parents=True)
            reg={'program_family':'010019A01E2F2000','update':{}}
            for name in ('main','sdk','subsdk0','rtld'):
                build=(bytes([{'main':1,'sdk':2,'subsdk0':3,'rtld':4}[name]])*20)+bytes(12)
                (update/name).write_bytes(b'NSO0'+bytes(60)+build)
                reg['update'][name]=build.hex()
            import hashlib
            (update/'main.npdm').write_bytes(b'META-test')
            reg['update']['npdm_sha256']=hashlib.sha256(b'META-test').hexdigest()
            (src/'tools/mp4inspect/build_registry.json').write_text(json.dumps(reg))
            self.assertEqual(verify_input(private,src),update/'main')
            with (update/'sdk').open('r+b') as f:
                f.seek(64);f.write(b'BAD')
            with self.assertRaises(ProbeError):verify_input(private,src)

    def test_good_child_report(self):
        s='result=HOST_ABI_TABLES_PASS\ncode=0\nnative_error=0\nmain=99388\nsdk=40076\nsubsdk0=14152\n'
        self.assertEqual(safe_child_parse(s)['sdk'],'40076')

    def test_reject_path_leak(self):
        with self.assertRaises(ProbeError):safe_child_parse('result=LOAD_BLOCKED\npath=C:\\private\\keys\n')

    def test_reject_bad_child_result(self):
        with self.assertRaises(ProbeError):safe_child_parse('result=EXECUTED_GAME\n')

    def test_reject_zero_module(self):
        with self.assertRaises(ProbeError):safe_child_parse('result=HOST_ABI_TABLES_PASS\ncode=0\nnative_error=0\nmain=1\nsdk=0\nsubsdk0=1\n')

    def test_reject_duplicate(self):
        with self.assertRaises(ProbeError):safe_child_parse('result=LOAD_BLOCKED\nresult=LOAD_BLOCKED\n')

    def test_safe_public_result(self):
        r=render('HOST_ABI_LOAD_BLOCKED',{'child_process':'NONZERO','native_error':126})
        self.assertIn('native_error=126',r)
        self.assertNotIn('C:\\',r)
        self.assertIn('boot_gate=BLOCKED',r)

    def test_boot_gate_is_not_bypassed(self):
        root=Path(__file__).resolve().parents[2]
        code=(root/'runtime/game_addresses.c').read_text()
        launcher=(root/'runtime/ui/launcher.mm').read_text()
        self.assertIn('return false;\n}\nconst GameVersion *game_version(void)',code)
        self.assertIn('MP4 boot disabled during runtime integration',launcher)

    def test_gamelib_id_is_calculated_in_host_object(self):
        root=Path(__file__).resolve().parents[2]
        game=(root/'runtime/gamelib.c').read_text()
        main=(root/'runtime/main.c').read_text()
        self.assertIn('"%s%s-%.16s", GAMELIB_ID',game)
        self.assertIn('v->build_id, counts, &native_error',main)
        self.assertNotIn('GAMELIB_ID,',main)

    def test_reject_oversized(self):
        with self.assertRaises(ProbeError):safe_child_parse('result='+('A'*5000))

if __name__=='__main__':unittest.main()
