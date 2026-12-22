#!/usr/bin/env python3
"""Tests for mp4_trim_llvm.py (made-up archive) and the committed allowlist."""
from pathlib import Path
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mp4_trim_llvm as t


class TrimTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.d = Path(self.tmp.name)
        self.zip = self.d / 'llvm-x.zip'
        with zipfile.ZipFile(self.zip, 'w') as z:
            for name in ('bin/clang.exe', 'include/a.h', 'busybox/bin/sh.exe', 'python/python.exe'):
                z.writestr('llvm-x/' + name, name)
        self.list = self.d / 'allow.txt'
        t.write_allowlist(self.zip, ['bin/clang.exe', 'include/a.h'], self.list)

    def test_only_listed_files(self):
        r = t.trim(self.zip, self.d / 'out', self.list)
        self.assertEqual({p.relative_to(self.d / 'out').as_posix() for p in (self.d / 'out').rglob('*') if p.is_file()},
                         {'bin/clang.exe', 'include/a.h'})
        self.assertEqual((r['files'], r['archive_files']), (2, 4))

    def test_never_overwrites(self):
        (self.d / 'out').mkdir()
        with self.assertRaisesRegex(t.TrimError, 'exists'):
            t.trim(self.zip, self.d / 'out', self.list)

    def test_other_archive(self):
        with zipfile.ZipFile(self.zip, 'a') as z:
            z.writestr('llvm-x/more', 'x')
        with self.assertRaisesRegex(t.TrimError, 'pinned'):
            t.trim(self.zip, self.d / 'out', self.list)

    def test_changed_or_missing_file(self):
        text = self.list.read_text()
        for i, (old, new, why) in enumerate(((text.splitlines()[-1][:64], '0' * 64, 'differs'), ('include/a.h', 'include/b.h', 'not in'))):
            self.list.write_text(text.replace(old, new))
            with self.assertRaisesRegex(t.TrimError, why):
                t.trim(self.zip, self.d / f'out{i}', self.list)

    def test_unsafe_paths(self):
        for bad in ('../x', '/x', 'c:/x', 'a\\b', 'a//b', ''):
            with self.assertRaises(t.TrimError):
                t.safe_rel(bad)

    def test_committed_allowlist(self):
        meta, files = t.read_allowlist(t.ALLOWLIST)
        self.assertEqual(meta['archive'], 'llvm-mingw-20261215-ucrt-x86_64.zip')
        for need in ('bin/clang.exe', 'bin/clang-23.exe', 'bin/ld.lld.exe', 'bin/x86_64-w64-mingw32-clang++.exe',
                     'x86_64-w64-mingw32/lib/libucrt.a', 'x86_64-w64-mingw32/lib/libc++.a',
                     'x86_64-w64-mingw32/lib/libunwind.a', 'include/c++/v1/vector', 'LICENSE.TXT'):
            self.assertIn(need, files)
        for rel in files:
            self.assertNotRegex(rel, r'(?i)busybox|python|aarch64|arm64|armv7|i686|i386|msxml|lldb|asan')


if __name__ == '__main__':
    unittest.main()
