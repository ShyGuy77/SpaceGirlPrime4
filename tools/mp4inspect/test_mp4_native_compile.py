import json
import pathlib
import shutil
import tempfile
import unittest
from unittest import mock

from mp4_native_compile import (CompileError, categorize, compile_single, format_report,
                                response_quote, private_location, validate_generation, sha)


class NativeCompileTests(unittest.TestCase):
    def test_categories_are_sanitized(self):
        self.assertEqual(categorize('x.c:12: error: use of undeclared identifier', 1), 'UNDECLARED_IDENTIFIER')
        self.assertEqual(categorize('fatal error: cpu.h file not found', 1), 'MISSING_INCLUDE_OR_FILE')
        self.assertEqual(categorize('secret symbol or path', 2), 'PROCESS_FAILURE')

    def test_report_never_includes_raw_errors(self):
        stats = {m: {'chunks':2, 'unsupported': 1 if m == 'sdk' else 0, 'fallbacks':3}
                 for m in ('main','sdk','subsdk0')}
        report = format_report('COMPILER_BLOCKERS', '', stats,
                               dict(total=7,compiled=2,cached=0,failed=1,skipped=4),
                               1, {'UNDECLARED_IDENTIFIER':1}, 'NOT_ATTEMPTED')
        self.assertIn('RESULT=COMPILER_BLOCKERS', report)
        self.assertIn('LIFT-001 STG remains unsupported', report)
        self.assertNotIn('Traceback', report)

    def test_response_quoting_supports_windows_path_with_spaces(self):
        self.assertEqual(response_quote(r'D:\Metroid Prime 4\local-private\a.o'),
                         '"D:/Metroid Prime 4/local-private/a.o"')
        with self.assertRaises(CompileError):
            response_quote('bad"path')

    def test_source_folder_not_a_valid_private_parent(self):
        with tempfile.TemporaryDirectory() as d:
            source = pathlib.Path(d) / 'source'
            source.mkdir()
            parent = source / 'local-private'
            parent.mkdir()
            with self.assertRaises(CompileError) as exc:
                private_location(parent, source)
            self.assertEqual(str(exc.exception), 'PRIVATE_DATA_INSIDE_SOURCE')

    def test_metadata_requires_exact_full_chunk_inventory(self):
        with tempfile.TemporaryDirectory() as d:
            root = pathlib.Path(d)
            fake_registry = root / 'build_registry.json'
            fake_registry.write_text(json.dumps({'update': {m:'a'*32 for m in ('main','sdk','subsdk0')}}))
            with mock.patch('mp4_native_compile.SCRIPT_DIR', root):
                with self.assertRaises(CompileError):
                    validate_generation(root)

    def test_real_compiler_creates_and_reuses_object(self):
        cc = shutil.which('clang')
        if not cc:
            self.skipTest('clang not available in test host')
        with tempfile.TemporaryDirectory() as d:
            root = pathlib.Path(d)
            (root / 'runtime').mkdir()
            source = root / 'sample.c'
            source.write_text('int mp4_compiler_fixture(void) { return 7; }\n')
            obj = root / 'object.o'
            status, msg = compile_single(cc, source, obj, root, 'test-config')
            self.assertEqual((status,msg), ('compiled',''))
            self.assertTrue(obj.is_file())
            self.assertEqual(compile_single(cc, source, obj, root, 'test-config'), ('cached',''))
            source.write_text('int mp4_compiler_fixture( { }\n')
            status, msg = compile_single(cc, source, obj, root, 'test-config')
            self.assertEqual(status,'error')
            self.assertTrue(msg in ('COMPILER_ERROR','PROCESS_FAILURE'))
            self.assertFalse(obj.with_suffix('.stamp.json').exists())

    def test_hash_is_repeatable(self):
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d) / 'a.c'
            p.write_text('a')
            first = sha(p)
            self.assertEqual(first, sha(p))
            p.write_text('b')
            self.assertNotEqual(first, sha(p))

    def test_compile_run_rejects_existing_report_without_touching_it(self):
        with tempfile.TemporaryDirectory() as d:
            root=pathlib.Path(d)
            report=root/'compile.txt'
            report.write_text('retain')
            from mp4_native_compile import run
            with self.assertRaises(CompileError) as exc:
                run(root,root/'source',report)
            self.assertEqual(str(exc.exception),'REPORT_ALREADY_EXISTS')
            self.assertEqual(report.read_text(),'retain')


if __name__ == '__main__':
    unittest.main()
