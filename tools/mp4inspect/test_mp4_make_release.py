#!/usr/bin/env python3
"""REL-01C: the release builder's checks, with small made-up files (the real package needs private inputs)."""
import hashlib
import io
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock
import zipfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import mp4_dlaa_module
import mp4_make_release as r
from test_mp4_prepare_o1 import make_fake_x64_dll

REPO = HERE.parents[1]


class MakeRelease(unittest.TestCase):
    def refuses(self, words, f, *args):
        with self.assertRaises(r.ReleaseError) as e:
            f(*args)
        self.assertIn(words, str(e.exception))

    def test_allowlist_refuses_unknown_changed_and_missing_files(self):
        files = {'a.txt': (b'a', 'MIT'), 'dir/b c.txt': (b'b', 'BSD-3-Clause')}
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / 'list.txt'
            r.write_allowlist(p, files)
            allowed = r.read_allowlist(p)
            p.write_text(p.read_text() + p.read_text().splitlines()[-1] + '\n')
            self.refuses('repeated', r.read_allowlist, p)
        r.check_allowlist(files, allowed)
        self.refuses('not in the allowlist: new.dll', r.check_allowlist, {**files, 'new.dll': (b'', 'MIT')}, allowed)
        self.refuses('differs from the allowlist: a.txt', r.check_allowlist, {**files, 'a.txt': (b'x', 'MIT')}, allowed)
        self.refuses('differs from the allowlist: a.txt', r.check_allowlist, {**files, 'a.txt': (b'a', 'GPL')}, allowed)
        self.refuses('but not in the package: a.txt', r.check_allowlist, {'dir/b c.txt': files['dir/b c.txt']}, allowed)

    def test_scan_refuses_private_and_game_files(self):
        for name in ('mp4-game.txt', 'larecomp.ini', 'x/any.ini', 'save/a', 'cache/shaders.bin', 'logs/play.log', 'mp4recomp.log',
                     'prepare/work/game-1/x.c', 'prepare/game/exefs/main', 'prepare/status/prepare.log',
                     'prepare/updates/staging/mp4recomp.exe', 'prepare/rollback/previous/rollback-manifest.json', 'romfs.bin',
                     'prod.keys', 'game.xci', 'a.nsp', 'exefs/main', 'lasgame-id1-rt-o1.dll', 'launcher-art/start screen/a.png',
                     'launcher-art/hero-v1-backup.jpg', 'Launcher-Art/PROVENANCE.md',
                     'tools/__pycache__/a.pyc', 'fonts/nintendo_ext_003.bfttf'):
            self.assertEqual(r.scan({name: b''}), [name + ': must never ship'], name)
        fine = ('mp4recomp.exe', 'ROLLBACK.cmd', 'tools/emergency-rollback.ps1',
                'prepare/src/build/mp4-id1/mp4recomp.dll.a', 'prepare/src/runtime/nvn/ngx/mp4_ngx.cpp',
                'prepare/src/runtime/nvn/ngx/mp4_ngx_bridge.def', 'prepare/src/runtime/nvn/mp4_ngx.h', 'README.txt', *r.ART)
        self.assertEqual(r.scan({name: b'' for name in fine}), [])

    def test_release_metadata_v2(self):
        meta = r.release_metadata(REPO)
        self.assertEqual(meta['package_format'], 2)
        self.assertEqual(meta['gamelib_identity'], r.IDENTITY)
        self.assertEqual(meta['implib_sha256'], r.IMPLIB_SHA256)
        self.assertEqual(meta['dlaa_sdk_commit'], mp4_dlaa_module.COMMIT)
        self.assertEqual(meta['install_layout_version'], 2)
        self.assertEqual(meta['trust_model'], 'integrity_only_unsigned')
        self.assertEqual(len(meta['shader_translator_id']), 12)

    def test_scan_refuses_nvidia_files_by_name_and_by_content(self):
        for name in ('nvngx_dlss.dll', 'mp4_ngx_bridge.dll', 'x/nvsdk_ngx_s.lib', 'include/nvsdk_ngx.h', 'LICENSE-NVIDIA-RTX-SDKs.txt'):
            self.assertEqual(r.scan({name: b'x'}), [name + ': an NVIDIA file'], name)
        with mock.patch.object(r, 'NVIDIA_HASHES', {hashlib.sha256(b'theirs').hexdigest()}):
            self.assertEqual(r.scan({'harmless.txt': b'theirs'}), ['harmless.txt: an NVIDIA file'])
        self.assertEqual(r.NVIDIA_HASHES, {d for d, _ in mp4_dlaa_module.PINS.values()})

    def test_import_tools(self):
        for name in ('tools/zaimport.exe', 'tools/mp4exefs.exe', 'private-import/x', 'LibHac.dll'):
            self.assertIn(name + ': an import tool that decrypts', r.scan({name: b'x'}), name)
        for data in (b'..LibHac..', 'LibHac'.encode('utf-16-le')):
            self.assertEqual(r.scan({'a.dll': data}), ['a.dll: an import tool that decrypts'])
        for name in ('prod.keys', 'my.keys', 'a/prod.keys.txt'):
            self.assertEqual(r.scan({name: b''}), [name + ': must never ship'], name)

    def test_scan_finds_paths_in_both_encodings(self):
        for path in ('C:\\Users\\somebody\\src\\x.c', 'd:/users/somebody/x', 'C:\\\\Users\\\\somebody\\\\x'):
            for enc in ('ascii', 'utf-16-le'):
                self.assertEqual(len(r.scan({'a.dll': b'\x01\0' + path.encode(enc) + b'\0\0'})), 1, (path, enc))
        self.assertEqual(r.scan({'a.dll': b'C:\\Users\\%s C:/Users/<USER>/x C:\\Windows\\Fonts'}), [])
        self.assertEqual(r.scan({'tools/python/python312.dll': b"splitroot('C:/Users/Barney')"}), [])
        self.assertEqual(len(r.scan({'other.dll': b"splitroot('C:/Users/Barney')"})), 1)
        private = ['D:\\Work Folder\\build']
        for hit in (b'd:/work folder/BUILD/x.c', 'D:\\Work Folder\\build'.encode('utf-16-le')):
            self.assertEqual(r.scan({'a': hit}, private), ['a: a private path or name'])

    def test_closure(self):
        dll = make_fake_x64_dll('id', import_name=b'kernel32.dll')
        needs = make_fake_x64_dll('id', import_name=b'helper.dll')
        r.check_closure({'helper.dll': dll, 'a.dll': needs, 'tools/x.dll': b'(not looked at)'})
        self.refuses('a.dll needs helper.dll', r.check_closure, {'a.dll': needs})
        self.refuses('not a 64-bit', r.check_closure, {'a.dll': b'MZ' + bytes(200)})
        vc = make_fake_x64_dll('id', import_name=b'vcruntime140.dll')
        r.check_closure({'amd_x.dll': vc})
        self.refuses('needs vcruntime140.dll', r.check_closure, {'a.dll': vc})

    def test_notices_must_name_exactly_what_is_there(self):
        n = b'`a.dll` `licenses/A.txt` `tools/x/L.TXT`'
        files = {'THIRD_PARTY_NOTICES.md': n, 'licenses/A.txt': b'', 'tools/x/L.TXT': b'', 'a.dll': b''}
        r.check_notices(files, dict.fromkeys(files, 'MIT'))
        self.refuses('licenses/B.txt', r.check_notices, {**files, 'licenses/B.txt': b''}, {})
        self.refuses('not in THIRD_PARTY_NOTICES.md: b.dll', r.check_notices, files, {'b.dll': 'MIT'})
        self.refuses('missing file: tools/x/L.TXT', r.check_notices, {k: v for k, v in files.items() if 'tools' not in k}, {})

    def test_zip_depends_only_on_the_contents(self):
        a, b = {'b': b'2', 'a/x': b'1' * 999}, {'a/x': b'1' * 999, 'b': b'2'}
        self.assertEqual(r.zip_bytes('P', a), r.zip_bytes('P', b))
        with zipfile.ZipFile(io.BytesIO(r.zip_bytes('P', a))) as z:
            self.assertEqual(z.namelist(), ['P/a/x', 'P/b'])
            self.assertEqual({e.date_time for e in z.infolist()}, {(1980, 1, 1, 0, 0, 0)})

    def test_downloads_are_pinned(self):
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / 'x.zip').write_bytes(b'other')
            self.refuses('not the pinned download: x.zip', r.pinned_download, td, {'url': 'https://h/x.zip', 'sha256': '0' * 64})
            self.refuses('missing', r.pinned_download, td, {'url': 'https://h/y.zip', 'sha256': '0' * 64})

    def test_unused_python_files_stay_out(self):
        def python_zip(names):
            out = io.BytesIO()
            with zipfile.ZipFile(out, 'w') as z:
                for n in names:
                    z.writestr(n, n)
            return out.getvalue()
        keep = {'python.exe', 'python312.dll', '_ssl.pyd', '_socket.pyd', 'unicodedata.pyd'}
        pins = {'tools': [{'url': 'https://h/python-3-embed.zip', 'sha256': ''}]}
        with mock.patch.object(r, 'load_pins', return_value=pins), mock.patch.object(r, 'pinned_download') as download:
            download.return_value = python_zip(keep | r.UNUSED_PYTHON)
            files = r.collect_tools(REPO, None)
            self.assertEqual(set(files), {'tools/python/' + n for n in keep | {'python312._pth'}})
            download.return_value = python_zip(keep | r.UNUSED_PYTHON - {'sqlite3.dll'})
            self.refuses('not in python-3-embed.zip: sqlite3.dll', r.collect_tools, REPO, None)
        allowed = r.read_allowlist(REPO / 'tools/release/release-allowlist.txt')
        self.assertFalse({'tools/python/' + n for n in r.UNUSED_PYTHON} & set(allowed))
        for n in ('unicodedata.pyd', '_ssl.pyd', '_hashlib.pyd', '_socket.pyd', '_ctypes.pyd'):
            self.assertIn('tools/python/' + n, allowed)

    def test_the_repository_files_agree(self):
        """The allowlist, the notices and the generator files as they are now (without the private inputs)."""
        allowed = r.read_allowlist(REPO / 'tools/release/release-allowlist.txt')
        self.assertEqual(r.scan(dict.fromkeys(allowed, b'')), [])
        self.assertFalse(set(allowed) & set(r.GENERATED))
        self.assertEqual({p for p, (_, lic) in allowed.items() if lic == r.ART_LICENSE}, set(r.ART))
        blob = b''.join((REPO / p).read_bytes() for p in r.GAMELIB_SRCS) + (r.GENFLAGS + '\n').encode()
        self.assertEqual(hashlib.sha256(blob).hexdigest()[:16], r.IDENTITY[:16])
        for rel, (digest, _) in allowed.items():  # a source file changed without the allowlist: say so here
            if rel.startswith('prepare/src/') and not rel.endswith('.dll.a'):
                data = (REPO / rel.removeprefix('prepare/src/')).read_bytes()
                self.assertEqual(hashlib.sha256(data).hexdigest(), digest, rel)
        _, llvm = r.mp4_trim_llvm.read_allowlist(REPO / 'tools/release/llvm-allowlist.txt')
        self.assertEqual({'tools/llvm/' + p: d for p, d in llvm.items()},
                         {p: d for p, (d, _) in allowed.items() if p.startswith('tools/llvm/')})
        pins = r.load_pins(REPO)
        self.assertTrue(all(len(i['sha256']) == 64 and i['url'].startswith('https://') for i in pins['tools'] + pins['sources']))
        docs = {n: (REPO / 'tools/release' / n).read_text(encoding='utf-8') for n in r.PLAYER_DOCS}
        for name, doc in docs.items():
            self.assertIn(name, allowed)
            self.assertTrue(doc.isascii(), name)  # (Notepad and the console show it the same)
            self.assertEqual([l for l in doc.splitlines() if len(l) > 121], [], name)
            for other in re.findall(r'\b[A-Z-]+\.(?:txt|md|cmd)\b', doc):
                self.assertIn(other, allowed, name + ' names ' + other)
        for name in ('README.txt', 'THIRD_PARTY_NOTICES.md'):
            self.assertIn('no NVIDIA software', (REPO / 'tools/release' / name).read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main()
