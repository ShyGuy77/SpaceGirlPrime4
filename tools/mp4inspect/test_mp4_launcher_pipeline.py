"""No game data required: synthetic end-to-end launcher orchestration tests."""
import tempfile
import unittest
import sys
from pathlib import Path
from unittest.mock import patch
import mp4_launcher_pipeline as m

class PipelineTests(unittest.TestCase):
    def test_04e_ui_fast_finish_and_timer_freeze(self):
        ui=(Path(__file__).parents[2]/'runtime/ui/launcher.mm').read_text(encoding='utf-8')
        self.assertIn('bool final_status = mp4_read_experiment_status()',ui)
        # Run 208: the launcher's line check must accept what status_write writes (lowercase keys, LF endings)
        self.assertIn("(c >= 'a' && c <= 'z')",ui)
        with tempfile.TemporaryDirectory() as t:
            f=Path(t)/'s.txt';m.status_write(f,'GENERATING_CODE',units_done=1,units_total=3)
            raw=f.read_bytes();self.assertNotIn(b'\r',raw)
            ok=lambda line:all(c.isascii() and (c.isalnum() or c in '_=') for c in line) and 0<len(line)<=96
            self.assertTrue(all(ok(l) for l in raw.decode('ascii').split('\n')[:4]))
        self.assertIn('g_mp4_finished_ms = now;',ui)
        self.assertIn('(g_mp4_finished_ms ? g_mp4_finished_ms : SDL_GetTicks())',ui)
        self.assertIn('MP4-0.3.0-alpha',ui)

    def test_04e_last_hle_symbol_report(self):
        with tempfile.TemporaryDirectory() as temp:
            details=('child_exit_code_hex=0xC0000409\n'
                     'last_hle_symbol=_ZN2nn2os4TestEv\n'
                     'private_log_hint=HOST_RUNTIME_FATAL_OTHER\n'
                     'result=STARTUP_FAILURE_CAPTURED\n')
            m.summary_write(Path(temp),'STARTUP_ATTEMPTED','WINDOWS_FAIL_FAST',details)
            report=(Path(temp)/'stage/MP4-04E/launch-update.txt').read_text()
            self.assertIn('last_hle_symbol=_ZN2nn2os4TestEv',report)
            self.assertIn('private_log_hint=HOST_RUNTIME_FATAL_OTHER',report)
            self.assertNotIn('gamepath',report)

    def test_04e_workspace_cache_separated(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            folder=root/'game-dumps';folder.mkdir()
            cache=m.workspace_cache_path(root,folder)
            self.assertEqual(cache.parent,root/'cache')
            self.assertFalse(folder in cache.parents)
            self.assertEqual(cache,m.workspace_cache_path(root,folder))

    def test_safe_category(self):
        self.assertEqual(m.safe_category('some-error'),'SOME_ERROR')
        self.assertEqual(m.safe_category('C:\\some\\sensitive.key'),'INTERNAL_ERROR')
        self.assertEqual(m.safe_category('abc\nprivate/path'),'INTERNAL_ERROR')

    def test_status_atomic_and_safe(self):
        with tempfile.TemporaryDirectory() as t:
            status = Path(t)/'status.txt'
            m.status_write(status,'BLOCKED','NO_KEYS')
            self.assertEqual(status.read_text(), 'stage=BLOCKED\ncategory=NO_KEYS\nunits_done=0\nunits_total=0\n')
            self.assertFalse(status.with_suffix('.pending').exists())

    def test_every_status_writer_uses_lf(self):  # (Run 208c: the compile progress, CRLF, never showed)
        here=Path(__file__).resolve().parent
        for py in sorted(here.glob('mp4_*.py')):
            lines=py.read_text(encoding='utf-8').splitlines()
            for i,line in enumerate(lines):
                if "write_text(f'stage=" in line:
                    self.assertIn("newline='\\n'",' '.join(lines[i:i+3]),f'{py.name}:{i+1}')

    def test_status_replace_retries_while_the_launcher_reads(self):  # (Run 208: "Access is denied")
        import os
        real=os.replace;calls=[]
        def flaky(a,b):
            calls.append(1)
            if len(calls)<4:raise PermissionError(13,'Access is denied')
            return real(a,b)
        with tempfile.TemporaryDirectory() as t:
            status=Path(t)/'launcher-status.txt'
            with patch.object(m.os,'replace',side_effect=flaky):
                m.status_write(status,'BLOCKED','NO_KEYS')
            self.assertEqual(len(calls),4)
            self.assertIn('category=NO_KEYS',status.read_text(encoding='ascii'))
            with patch.object(m.os,'replace',side_effect=PermissionError(13,'Access is denied')):
                with self.assertRaises(PermissionError):m.replace_retrying(Path(t)/'a',Path(t)/'b',seconds=0.05)
                m.status_write(status,'GENERATING_CODE',units_done=7,units_total=3000)  # (always refused: written in place)
            self.assertEqual(status.read_text(encoding='ascii'),
                             'stage=GENERATING_CODE\ncategory=NONE\nunits_done=7\nunits_total=3000\n')
            self.assertFalse(status.with_suffix('.pending').exists())

    def test_no_unrecognized_stages(self):
        with tempfile.TemporaryDirectory() as t:
            with self.assertRaises(m.PipelineError):
                m.status_write(Path(t)/'x','BOOT_SUCCESS')

    def test_progress_counts_are_factual_and_bounded(self):
        with tempfile.TemporaryDirectory() as t:
            f=Path(t)/'status.txt'
            m.status_write(f,'COMPILING_NATIVE',units_done=165,units_total=814)
            self.assertIn('units_done=165\nunits_total=814\n',f.read_text())
            for done,total in ((815,814),(-1,814),(0,100001)):
                with self.assertRaises(m.PipelineError):
                    m.status_write(f,'COMPILING_NATIVE',units_done=done,units_total=total)

    def test_compile_log_counter_is_sanitized(self):
        raw=b'C:\\private\\game\\code.c: some private error\n[03A] 15/814 units processed; 0 failed.\n'
        self.assertEqual(m.parse_compile_progress(raw,814),15)
        self.assertEqual(m.parse_compile_progress(raw,813),0)
        self.assertEqual(m.parse_compile_progress(b'[03A] 999/814 units processed;',814),0)
        self.assertEqual(m.parse_compile_progress(b'secret=200/814',814),0)

    def test_startup_report_is_sanitized_and_useful(self):
        report=('private_path=C:\\private\\game\nchild_exit_code_hex=0xC0000409\n'
                'child_exit_category=WINDOWS_FAIL_FAST\n'
                'last_verified_stage=HLE_DISPATCH_OBSERVED\n'
                'hle_dispatch_observed=YES\nresult=STARTUP_FAILURE_CAPTURED\n')
        with tempfile.TemporaryDirectory() as t:
            m.summary_write(Path(t),'STARTUP_ATTEMPTED','WINDOWS_FAIL_FAST',report)
            public=(Path(t)/'stage/MP4-04E/launch-update.txt').read_text()
            self.assertIn('child_exit_code_hex=0xC0000409',public)
            self.assertIn('last_verified_stage=HLE_DISPATCH_OBSERVED',public)
            self.assertNotIn('private_path',public)
            self.assertNotIn('C:',public)

    def test_live_compiler_counter_end_to_end(self):
        # Genuine short subprocess, no game files and no mocked log parser.
        with tempfile.TemporaryDirectory() as t:
            root=Path(t)
            script=("import time\n"
                    "print('[03A] 3/5 units processed; 0 failed.', flush=True)\n"
                    "time.sleep(0.7)\n")
            ok=m.run_private_tool([sys.executable,'-c',script],root/'private.log',
                                  compile_status=(root/'status.txt',5))
            self.assertTrue(ok)
            status=(root/'status.txt').read_text()
            self.assertIn('stage=COMPILING_NATIVE',status)
            self.assertIn('units_total=5',status)
            self.assertIn('units_done=3',status)

    def test_unknown_startup_category_never_leaks(self):
        report='child_exit_category=C:\\private\\game\nlast_verified_stage=BAD\nresult=STARTUP_FAILURE_CAPTURED\n'
        details=m.startup_details(report)
        self.assertEqual(details['child_exit_category'],'UNCLASSIFIED')
        self.assertEqual(details['last_verified_stage'],'NOT_AVAILABLE')

    def test_packages_unique(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t)
            for name in ('game.xci','update.nsp','prod.keys'):(root/name).write_bytes(b'X')
            xci,nsp,keys=m.select_packages(root)
            self.assertEqual((xci.name,nsp.name,keys.name),('game.xci','update.nsp','prod.keys'))
            (root/'more.nsp').write_bytes(b'X')
            with self.assertRaisesRegex(m.PipelineError,'NEED_ONE_XCI_ONE_NSP'):m.select_packages(root)

    def test_no_keys(self):
        with tempfile.TemporaryDirectory() as t:
            with self.assertRaises(m.PipelineError): m.select_packages(Path(t))

    def test_private_tree_check(self):
        with tempfile.TemporaryDirectory() as t:
            r=Path(t)
            (r/'source').mkdir();(r/'preview').mkdir();(r/'source'/'private').mkdir()
            with self.assertRaises(m.PipelineError):m.private_is_valid(r/'source'/'private',r/'source',r/'preview')

    def test_extracted_inventory(self):
        with tempfile.TemporaryDirectory() as t:
            r=Path(t)
            self.assertFalse(m.extracted(r))
            for ver in ('base','update'):
                (r/ver).mkdir()
                for mod in ('main','sdk','subsdk0','main.npdm','rtld'):(r/ver/mod).touch()
            self.assertTrue(m.extracted(r))

    def test_pipeline_reuse_and_crash_classification(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t);source=root/'source';preview=root/'preview';p=root/'private'
            (source/'.git').mkdir(parents=True)
            (preview/'MP4ReCOMP').mkdir(parents=True)
            (preview/'MP4ReCOMP'/'lasrecomp.exe').touch()
            for ver in ('base','update'):
                (p/ver).mkdir(parents=True)
                for mod in ('main','sdk','subsdk0','main.npdm','rtld'):(p/ver/mod).touch()
            (p/'MP4-02B-generated/update/first-run').mkdir(parents=True)
            status=root/'stage/MP4-04E/launcher-status.txt'
            def mock_exec(args, log, **kwargs):
                # Only the bounded startup should be invoked on a complete cache.
                self.assertIn('mp4_startup_failure.py', str(args[2]))
                (root/'stage/MP4-04E/runs').mkdir(parents=True, exist_ok=True)
                Path(args[-1]).write_text('child_process=EXITED_NONZERO\nchild_exit_code_hex=0xC0000409\nchild_exit_category=WINDOWS_FAIL_FAST\nlast_verified_stage=HLE_DISPATCH_OBSERVED\nhle_dispatch_observed=YES\nresult=STARTUP_FAILURE_CAPTURED\n')
                return True
            with patch.object(m,'make_env',return_value=(Path('clang'),Path('make'))), \
                 patch.object(m,'validate_generation',return_value=([],{})), \
                 patch.object(m,'library_ready',return_value=True), \
                 patch.object(m,'run_private_tool',side_effect=mock_exec) as call:
                self.assertEqual(m.run(p,root,status),0)
                self.assertEqual(call.call_count,1)
            self.assertIn('stage=STARTUP_CRASHED', status.read_text())
            self.assertIn('category=WINDOWS_FAIL_FAST',status.read_text())

    def test_raw_package_to_startup_pipeline(self):
        with tempfile.TemporaryDirectory() as t:
            root=Path(t); source=root/'source'; preview=root/'preview'; selected=root/'gamefiles'
            (source/'.git').mkdir(parents=True)
            (preview/'MP4ReCOMP/tools').mkdir(parents=True)
            (preview/'MP4ReCOMP'/'lasrecomp.exe').touch()
            (preview/'MP4ReCOMP/tools/mp4exefs.exe').touch()
            selected.mkdir()
            for name in ('base.xci','patch.nsp','prod.keys'):
                (selected/name).write_bytes(b'example')
            private=m.workspace_cache_path(root,selected)
            status=root/'stage/MP4-04E/launcher-status.txt'
            invoked=[]
            def fake_tool(args, log, **kwargs):
                args=list(map(str,args))
                invoked.append(args)
                if '--extract' in args:
                    self.assertIn('mp4exefs.exe',args[0])
                    for release in ('base','update'):
                        (private/release).mkdir(parents=True)
                        for mod in ('main','sdk','subsdk0','rtld','main.npdm'):
                            (private/release/mod).touch()
                elif 'mp4_full_lift.py' in args[2]:
                    (private/'MP4-02B-generated/update/first-run').mkdir(parents=True)
                elif 'mp4_native_compile.py' in args[2]:
                    (private/'MP4-03A-built/update').mkdir(parents=True)
                    (private/'MP4-03A-built/update/lasgame-experimental.dll').touch()
                elif 'mp4_native_abi.py' in args[2]:
                    pass
                elif 'mp4_startup_failure.py' in args[2]:
                    Path(args[-1]).write_text('child_process=EXITED_NONZERO\nchild_exit_code_hex=0xC0000409\nchild_exit_category=WINDOWS_FAIL_FAST\nlast_verified_stage=HLE_DISPATCH_OBSERVED\nhle_dispatch_observed=YES\nresult=STARTUP_FAILURE_CAPTURED\n')
                return True
            with patch.object(m,'make_env',return_value=(Path('clang'),Path('make'))), \
                 patch.object(m,'validate_generation',return_value=([],{})), \
                 patch.object(m,'library_ready',side_effect=[False,True]), \
                 patch.object(m,'run_private_tool',side_effect=fake_tool):
                self.assertEqual(m.run(selected,root,status),0)
            self.assertEqual(len(invoked),5)
            self.assertFalse((selected/'MP4ReCOMP-private').exists())
            self.assertEqual(sorted(p.name for p in selected.iterdir()), ['base.xci','patch.nsp','prod.keys'])
            self.assertTrue((private/'base/main').is_file())
            self.assertEqual((root/'stage/MP4-04E/launch-update.txt').read_text().splitlines()[2],
                             'result=STARTUP_ATTEMPTED')

    def test_preview_source_not_allowed(self):
        with tempfile.TemporaryDirectory() as t:
            r=Path(t)
            (r/'src').mkdir();(r/'preview').mkdir()
            with self.assertRaises(m.PipelineError):m.private_is_valid(r/'src',r/'src',r/'preview')

if __name__=='__main__':unittest.main()
