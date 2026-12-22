#!/usr/bin/env python3
"""REL-01C: the optional DLAA module step. No network and no NVIDIA file: small stand-ins replace the pinned files."""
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
import mp4_dlaa_module as m
from test_mp4_prepare_o1 import make_fake_x64_dll

DATA = {rel: (rel * 9).encode() for rel in m.PINS}
FAKE = {rel: (hashlib.sha256(b).hexdigest(), len(b)) for rel, b in DATA.items()}


class Web:
    def __init__(self, files=None, error=None):
        self.files, self.error, self.asked = files or DATA, error, []

    def open(self, url, timeout):
        self.asked.append(url)
        if self.error:
            raise self.error
        return io.BytesIO(self.files[url.removeprefix(m.BASE_URL)])


class DlaaModule(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.d = Path(td.name)
        p = mock.patch.object(m, 'PINS', FAKE)
        p.start()
        self.addCleanup(p.stop)
        self.app = self.d / 'app'
        (self.app / 'prepare/status').mkdir(parents=True)
        (self.app / m.HOST_MODULE).write_bytes(b'exe')
        self.cache = self.d / 'cache'
        self.status = self.app / 'prepare/status/dlaa-status.txt'
        self.receipt = self.d / 'receipt.json'
        self.accept()

    def accept(self, **change):
        self.receipt.write_text(json.dumps({'accepted': True, 'license': m.LICENSE_NAME, 'sdk_commit': m.COMMIT, **change}))

    def stops(self, category, f, *args, **kw):
        with self.assertRaises(m.PipelineError) as e:
            f(*args, **kw)
        self.assertEqual(str(e.exception), category)

    def go(self, web, *more):
        bin_ = self.app / 'tools/llvm/bin'
        bin_.mkdir(parents=True, exist_ok=True)
        (bin_ / m.CXX).write_bytes(b'cxx')
        (self.app / 'tool-files.json').write_text(json.dumps({'tools/llvm/bin/' + m.CXX: m.sha_file(bin_ / m.CXX)}))

        def build(cxx, source, sdk, work, log):
            work.mkdir()
            (work / m.BRIDGE).write_bytes(b'bridge')
            return work / m.BRIDGE
        with mock.patch.object(m, 'verify_bundle'), mock.patch.object(m, 'build', build), \
                mock.patch.object(m.mp4_standalone, 'toolchain', lambda layout: layout.install / 'tools/llvm/bin/clang.exe'), \
                mock.patch.object(m.urllib.request, 'build_opener', lambda: web), mock.patch.object(m.time, 'sleep'):
            return m.main(['--install', str(self.app), '--status', str(self.status), '--receipt', str(self.receipt),
                           '--cache', str(self.cache), *more])

    def test_accepted_download_places_the_module(self):
        self.assertEqual(self.go(Web()), 0)
        self.assertEqual(self.status.read_bytes(), b'stage=READY\ncategory=NONE\nunits_done=0\nunits_total=0\n')
        self.assertEqual((self.app / m.BRIDGE).read_bytes(), b'bridge')
        self.assertEqual((self.app / 'nvngx_dlss.dll').read_bytes(), DATA[m.SDK_DLL])
        self.assertEqual((self.app / m.LICENSE_DEST).read_bytes(), DATA[m.SDK_LICENSE])

    def test_nothing_is_downloaded_without_acceptance(self):
        for change in ({'accepted': False}, {'accepted': 'yes'}, {'license': 'other'}, {'sdk_commit': 'other'}, None):
            if change is None:
                self.receipt.unlink()
            else:
                self.accept(**change)
            web = Web()
            self.assertEqual(self.go(web), 1)
            self.assertEqual(web.asked, [])
            self.assertIn('category=DLAA_NOT_ACCEPTED\n', self.status.read_text())
        self.assertFalse(self.cache.exists())

    def test_offline_and_wrong_files_leave_the_program_alone(self):
        before = sorted(p.name for p in self.app.iterdir())
        for web, category in ((Web(error=OSError('offline')), 'DLAA_DOWNLOAD_FAILED'),
                              (Web({**DATA, m.SDK_DLL: b'x' * FAKE[m.SDK_DLL][1]}), 'DLAA_DOWNLOAD_MISMATCH'),
                              (Web({**DATA, m.SDK_DLL: DATA[m.SDK_DLL] + b'x'}), 'DLAA_DOWNLOAD_MISMATCH')):
            self.assertEqual(self.go(web), 1)
            self.assertIn('stage=BLOCKED\ncategory=' + category + '\n', self.status.read_text())
        self.assertFalse(set(p.name for p in self.app.iterdir()) - set(before) - {'tools', 'tool-files.json'})
        self.assertEqual(list(self.cache.rglob('*.part')), [])

    def test_cached_files_are_not_downloaded_again(self):
        m.fetch(self.cache, mock.Mock(), Web())
        web = Web()
        m.fetch(self.cache, mock.Mock(), web)
        self.assertEqual(web.asked, [])

    def test_zip(self):
        def make(files, top='DLSS-x/'):
            p = self.d / 'sdk.zip'
            with zipfile.ZipFile(p, 'w') as z:
                for rel, b in files.items():
                    z.writestr(top + rel, b)
            return p
        self.assertEqual(self.go(Web(error=AssertionError()), '--zip', str(make(DATA))), 0)
        for files in ({**DATA, m.SDK_LIB: b'old'}, {m.SDK_LIB: DATA[m.SDK_LIB]}):
            self.stops('DLAA_ZIP_WRONG_VERSION', m.import_zip, make(files), self.d / 'other', mock.Mock())
        self.stops('DLAA_ZIP_UNREADABLE', m.import_zip, self.receipt, self.d / 'other', mock.Mock())

    def test_a_different_file_is_kept_as_previous(self):
        (self.app / m.BRIDGE).write_bytes(b'older')
        self.assertEqual(self.go(Web()), 0)
        self.assertEqual((self.app / (m.BRIDGE + '.previous')).read_bytes(), b'older')

    def test_bridge_check(self):
        dll = self.d / 'x.dll'
        for data in (b'no', make_fake_x64_dll('id')):
            dll.write_bytes(data)
            self.stops('DLAA_BUILD_UNEXPECTED', m.check_bridge, dll)
        with mock.patch.object(m, 'pe_metadata', lambda d: (m.EXPORTS, {'kernel32.dll', 'api-ms-win-crt-heap-l1-1-0.dll'})):
            m.check_bridge(dll)
        with mock.patch.object(m, 'pe_metadata', lambda d: (m.EXPORTS, {'libc++.dll'})):
            self.stops('DLAA_BUILD_UNEXPECTED', m.check_bridge, dll)

    def test_the_launcher_and_the_export_list_agree_with_this(self):
        ui = (HERE.parents[1] / 'runtime/ui/dlaa_ui.h').read_text(encoding='utf-8')
        self.assertIn(f'#define DLAA_SDK_COMMIT "{m.COMMIT}"', ui)
        self.assertIn(f'#define DLAA_LICENSE_NAME "{m.LICENSE_NAME}"', ui)
        # the receipt as the launcher writes it is accepted here, and has what the launcher looks for when it reads it back
        c = re.search(r'fprintf\(f, (.*?),\s*t\.wYear', ui, re.S)[1]
        for name, value in (('DLAA_LICENSE_NAME', m.LICENSE_NAME), ('DLAA_SDK_COMMIT', m.COMMIT)):
            c = c.replace(name, '"' + value + '"')
        written = ''.join(re.findall(r'"((?:[^"\\]|\\.)*)"', c)).replace('\\"', '"').replace('\\n', '\n')
        self.receipt.write_text(written % (2026, 12, 21, 9, 0, 0))
        m.check_acceptance(self.receipt)
        for looked_for in ('"accepted": true', f'"license": "{m.LICENSE_NAME}"', f'"sdk_commit": "{m.COMMIT}"'):
            self.assertIn(looked_for, written)
        lines = (HERE.parents[1] / 'runtime/nvn/ngx/mp4_ngx_bridge.def').read_text().split('EXPORTS')[-1].split()
        self.assertEqual(set(lines), m.EXPORTS)

    def test_every_stop_here_has_a_text_in_the_launcher(self):
        ui = (HERE.parents[1] / 'runtime/ui/dlaa_ui.h').read_text(encoding='utf-8')
        texts = set(re.findall(r'\{"([A-Z_]+)", "', ui))
        raised = set(re.findall(r"'((?:DLAA|LOW)_[A-Z_]+)'", (HERE / 'mp4_dlaa_module.py').read_text(encoding='utf-8')))
        self.assertEqual(raised - texts - set(m.STAGES), {'DLAA_NOT_ACCEPTED'})  # (the launcher writes the receipt first)

    def test_a_stop_then_a_retry_with_the_same_receipt(self):
        """Offline after Prepare, then later from Settings: the receipt stays, and the module goes in."""
        self.assertEqual(self.go(Web(error=OSError('offline'))), 1)
        self.assertFalse((self.app / m.BRIDGE).exists())
        self.assertTrue(self.receipt.exists())
        self.assertEqual(self.go(Web()), 0)
        self.assertTrue((self.app / m.BRIDGE).exists())


if __name__ == '__main__':
    unittest.main()
