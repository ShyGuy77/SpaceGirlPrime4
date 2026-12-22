import json
import pathlib
import shutil
import tempfile
import unittest

from mp4_native_opt import (OptError, auto_jobs, build_obj_cache, check_link_paths, compile_unit, config_digest,
                            opt_flags, verify_inputs, JOB_MEM)
from mp4_native_compile import flags, sha


class NativeOptTests(unittest.TestCase):
    def test_only_the_opt_level_changes(self):
        src = pathlib.Path('/x/source')
        base = flags(src)
        for opt, head in (('O1', ['-O1']), ('O2', ['-O2']), ('O1V', ['-O1', '-DGUEST_VOLATILE'])):
            got = opt_flags(src, opt)
            self.assertEqual(got[:len(head)], head)
            self.assertEqual(got[len(head):], base[1:])
            self.assertNotIn('-O0', got)
        with self.assertRaises(OptError):
            opt_flags(src, 'O3')

    def test_jobs_are_bounded_by_memory_and_cpus(self):
        self.assertEqual(auto_jobs(32, 0), 4)                    # memory unknown: 4
        self.assertEqual(auto_jobs(32, 64 << 30), 24)            # cap
        self.assertEqual(auto_jobs(32, 8 * JOB_MEM), 6)          # 75% of 8 budgets
        self.assertEqual(auto_jobs(4, 64 << 30), 2)              # two CPUs left free
        self.assertEqual(auto_jobs(1, 1), 1)

    def test_link_inputs_must_stay_in_the_dev_folder(self):
        with tempfile.TemporaryDirectory() as d:
            dev = pathlib.Path(d) / 'dev'
            other = pathlib.Path(d) / 'Metroid Prime 4' / 'MP4ReCOMP'
            dev.mkdir()
            other.mkdir(parents=True)
            inside, outside = dev / 'a.o', other / 'b.o'
            inside.write_bytes(b'x')
            outside.write_bytes(b'x')
            check_link_paths([inside], dev)
            with self.assertRaises(OptError):
                check_link_paths([inside, outside], dev)
            with self.assertRaises(OptError):
                check_link_paths([dev / 'missing.o'], dev)

    def test_inputs_must_match_the_o0_stamps(self):
        with tempfile.TemporaryDirectory() as d:
            root = pathlib.Path(d)
            c = root / 'gen' / 'main_000.c'
            c.parent.mkdir()
            c.write_text('int a;')
            st = root / 'MP4-03A-built' / 'update' / 'obj' / 'main' / 'main_000.stamp.json'
            st.parent.mkdir(parents=True)
            st.write_text(json.dumps({'source_hash': sha(c)}))
            hashes, info = verify_inputs(root, [('main', c)], False)
            self.assertEqual(info['same_as_o0'], 1)
            c.write_text('int b;')
            with self.assertRaises(OptError):
                verify_inputs(root, [('main', c)], False)
            _, info = verify_inputs(root, [('main', c)], True)
            self.assertEqual(info['changed'], 1)

    def test_real_compile_creates_reuses_and_separates_configs(self):
        cc = shutil.which('clang')
        if not cc:
            self.skipTest('clang not available')
        with tempfile.TemporaryDirectory() as d:
            root = pathlib.Path(d)
            rt = root / 'runtime'
            rt.mkdir()
            for h in ('cpu.h', 'simd.h', 'simd_fp.h', 'gamelib.h'):
                (rt / h).write_text('/* */\n')
            src = root / 'u.c'
            src.write_text('int f(int x) { int y = x * 3; return y + 1; }\n')
            out = root / 'obj' / 'u.o'
            o1 = [f for f in opt_flags(root, 'O1') if f != '-march=x86-64-v3' or shutil.which('true')]
            cfg1 = config_digest(root, o1, cc, 'v')
            self.assertEqual(compile_unit(cc, o1, src, sha(src), out, cfg1, False)[0], 'compiled')
            self.assertEqual(compile_unit(cc, o1, src, sha(src), out, cfg1, False)[0], 'cached')
            o2 = opt_flags(root, 'O2')
            cfg2 = config_digest(root, o2, cc, 'v')
            self.assertNotEqual(cfg1, cfg2)
            self.assertEqual(compile_unit(cc, o2, src, sha(src), out, cfg2, False)[0], 'compiled')
            src.write_text('int f( {\n')
            state, why, _, _ = compile_unit(cc, o2, src, sha(src), out, cfg2, False)
            self.assertEqual(state, 'error')
            self.assertFalse(out.with_suffix('.stamp.json').exists())

    def test_content_hash_cache_reuses_across_shifted_chunk_names(self):
        with tempfile.TemporaryDirectory() as d:
            root = pathlib.Path(d)
            src_old = root / 'old' / 'main_162.c'
            src_new = root / 'new' / 'main_161.c'
            src_old.parent.mkdir()
            src_new.parent.mkdir()
            src_old.write_text('int f(void) { return 42; }\n')
            src_new.write_text('int f(void) { return 42; }\n')
            old_obj = root / 'cache' / 'main' / 'main_162.o'
            old_obj.parent.mkdir(parents=True)
            old_obj.write_bytes(b'FAKE_COFF_OBJECT_BYTES')
            cfg = 'deadbeef'
            old_stamp = old_obj.with_suffix('.stamp.json')
            old_stamp.write_text(json.dumps({
                'source_hash': sha(src_old),
                'config': cfg,
                'object_hash': sha(old_obj),
            }))
            idx = build_obj_cache(root / 'cache', cfg)
            self.assertIn(('main', sha(src_new)), idx)
            self.assertEqual(build_obj_cache(root / 'cache', 'other_cfg'), {})
            out_obj = root / 'out' / 'main' / 'main_161.o'
            state, why, _, _ = compile_unit('nonexistent-clang', [], src_new, sha(src_new), out_obj, cfg, False,
                                            cache_entry=idx[('main', sha(src_new))])
            self.assertEqual(state, 'cached')
            self.assertEqual(why, '')
            self.assertEqual(out_obj.read_bytes(), b'FAKE_COFF_OBJECT_BYTES')


if __name__ == '__main__':
    unittest.main()
