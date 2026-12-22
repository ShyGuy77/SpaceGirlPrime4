import importlib.util
from pathlib import Path
import sys
import subprocess
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0,str(Path(__file__).parent))
p=Path(__file__).with_name('mp4_startup_failure.py')
spec=importlib.util.spec_from_file_location('mp4_startup_failure',p)
m=importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

class StartupFailureTests(unittest.TestCase):
    def baseline(self):
        return '\n'.join('stage='+x for x in m.BASE)+'\n'
    def test_04e_last_hle_symbol_sanitized(self):
        with tempfile.TemporaryDirectory() as temp:
            log=Path(temp)/'runtime.private.log'
            log.write_bytes(b'[mp4-04e] hle_symbol=<rtld_init_sdk>\n'
                            b'[mp4-04e] hle_symbol=_ZN2nn2os4TestEv\n')
            self.assertEqual(m.last_hle_symbol(log),'_ZN2nn2os4TestEv')
            self.assertIn('last_hle_symbol=_ZN2nn2os4TestEv',
                          m.safe_result(hle_symbol=m.last_hle_symbol(log)))
            log.write_bytes(b'[mp4-04e] hle_symbol=C:\\my_keys\\prod.keys\n')
            self.assertEqual(m.last_hle_symbol(log),'NONE_RECORDED')
            self.assertNotIn('my_keys',m.safe_result(hle_symbol='C:\\my_keys\\prod.keys'))

    def test_04e_host_fatal_classification(self):
        with tempfile.TemporaryDirectory() as temp:
            p=Path(temp)/'log';p.write_bytes(b'FATAL: unimplemented svc 0x77\n')
            self.assertEqual(m.log_hint(p),'UNIMPLEMENTED_SWITCH_SVC')
            p.write_bytes(b'FATAL: svcBreak 0x99\n')
            self.assertEqual(m.log_hint(p),'GUEST_BREAK_ASSERTION')
            p.write_bytes(b'FATAL: previously unclassified runtime error\n')
            self.assertEqual(m.log_hint(p),'HOST_RUNTIME_FATAL_OTHER')

    def test_01_parser_normal(self):
        raw=self.baseline()+'stage=GUEST_ENTRY_DISPATCH_RESOLVED\nstage=ENTRY_NATIVE_CALL_BOUNDARY\n'
        self.assertEqual(m.parse_progress(raw)[0][-1],'ENTRY_NATIVE_CALL_BOUNDARY')
    def test_02_thread_race(self):
        raw=self.baseline()+'stage=GUEST_ENTRY_DISPATCH_RESOLVED\nstage=MAIN_THREAD_STARTED\n'
        self.assertEqual(m.parse_progress(raw)[0][-1],'MAIN_THREAD_STARTED')
    def test_03_partial_crash_line(self):
        stages,part=m.parse_progress(self.baseline()+'stage=GUEST_ENTR')
        self.assertTrue(part)
        self.assertEqual(stages[-1],'MAIN_THREAD_CREATED')
    def test_04_reject_payload(self):
        with self.assertRaises(m.ReportError):m.parse_progress(self.baseline()+'secret=C:\\keys\n')
    def test_05_reject_bad_stage(self):
        with self.assertRaises(m.ReportError):m.parse_progress(self.baseline()+'stage=LEAK\n')
    def test_06_reject_reordered_base(self):
        with self.assertRaises(m.ReportError):m.parse_progress('stage=MODULES_MAPPED\n')
    def test_07_reject_duplicate(self):
        with self.assertRaises(m.ReportError):m.parse_progress(self.baseline()+'stage=MAIN_THREAD_CREATED\n')
    def test_08_access_violation(self):
        self.assertEqual(m.windows_exit(-1073741819),('0xC0000005','WINDOWS_ACCESS_VIOLATION'))
    def test_09_stack_overflow(self):
        self.assertEqual(m.windows_exit(0xC00000FD)[1],'WINDOWS_STACK_OVERFLOW')
    def test_10_process_nonzero(self):
        self.assertEqual(m.windows_exit(95)[1],'PROCESS_EXIT_NONZERO')
    def test_11_timeout(self):
        self.assertEqual(m.windows_exit(None,True),('NOT_AVAILABLE','WATCHDOG_TIMEOUT'))
    def test_12_log_allowlist(self):
        with tempfile.TemporaryDirectory() as tmp:
            f=Path(tmp)/'private.log'
            f.write_bytes(b'path: C:\\my-game\\bad.log\nno function at 0x77abc\n')
            self.assertEqual(m.log_hint(f),'TRANSLATED_TARGET_MISSING')
            self.assertNotIn('my-game',m.safe_result(hint=m.log_hint(f)))
    def test_13_unknown_log(self):
        with tempfile.TemporaryDirectory() as tmp:
            f=Path(tmp)/'private.log';f.write_bytes(b'private secret\n')
            self.assertEqual(m.log_hint(f),'NONE_RECOGNIZED')
    def test_14_sanitized_output(self):
        result=m.safe_result(state='STARTUP_FAILURE_CAPTURED',stages=m.BASE,
                     process='EXITED_NONZERO',exit_hex='0xC0000005',
                     exit_category='WINDOWS_ACCESS_VIOLATION',hint='TRANSLATED_TARGET_MISSING')
        self.assertIn('0xC0000005',result)
        self.assertNotIn('\\',result)
        self.assertNotIn('0x77abc',result)
    def test_15_bad_args_not_leaked(self):
        result=m.safe_result(state='C:\\private',exit_hex='C:\\private',hint='C:\\private')
        self.assertNotIn('C:\\private',result)
    def test_16_play_not_unlocked(self):
        root=p.parents[2]
        text=(root/'runtime/game_addresses.c').read_text(encoding='utf-8')
        self.assertIn('return false;',text)
        launcher=(root/'runtime/ui/launcher.mm').read_text(encoding='utf-8')
        self.assertIn('#define LARECOMP_VERSION "MP4-0.3.0-alpha"',launcher)
    def test_17_native_markers(self):
        root=p.parents[2]
        main=(root/'runtime/main.c').read_text(encoding='utf-8')
        disp=(root/'runtime/dispatch.c').read_text(encoding='utf-8')
        for token in ('ENTRY_NATIVE_CALL_BOUNDARY','HLE_DISPATCH_OBSERVED',
                      'SUBSEQUENT_DISPATCH_OBSERVED','pthread_mutex_lock'):
            self.assertIn(token,main)
        self.assertIn('mp4_04b_guest_call_boundary(c->pc)',disp)
        self.assertIn('mp4_04b_hle_dispatch_observed()',disp)
    def test_18_result_no_guest_success_claim(self):
        r=m.safe_result(state='STARTUP_CHILD_EXITED_ZERO',stages=m.BASE)
        self.assertIn('guest_boot=NOT_PROVEN',r)
    def test_19_no_reuse_existing_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp)/'04B.txt';path.write_text('preserved')
            with patch.object(m,'validate',side_effect=AssertionError('should not be called')):
                out,ran=m.run(Path(tmp),Path(tmp),Path(tmp),Path(tmp),path)
            self.assertFalse(ran)
            self.assertEqual(path.read_text(),'preserved')
    def test_20_no_progress_is_not_boot(self):
        self.assertEqual(m.safe_result().split('guest_boot=')[1].split('\n')[0],'NOT_PROVEN')
    def test_21_synthetic_crash_capture_without_game_files(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            def fake_run(args,**kw):
                Path(args[4]).write_text(self.baseline()+
                    'stage=GUEST_ENTRY_DISPATCH_RESOLVED\n'+
                    'stage=ENTRY_NATIVE_CALL_BOUNDARY\n',encoding='ascii')
                return type('Result',(),{'returncode':0xC0000005})()
            with patch.object(m,'validate',return_value=(root/'exe',root/'exefs',root/'private.dll')):
                with patch.object(m.subprocess,'run',side_effect=fake_run):
                    out,ran=m.run(root,root,root,root,root/'public-report.txt')
            self.assertTrue(ran)
            self.assertIn('child_exit_code_hex=0xC0000005',out)
            self.assertIn('native_entry_call_boundary=YES',out)
            self.assertIn('result=STARTUP_FAILURE_CAPTURED',out)
            self.assertNotIn(str(root),out)
    def test_22_synthetic_child_timeout_without_game_files(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            def fake_run(args,**kw):
                Path(args[4]).write_text(self.baseline(),encoding='ascii')
                raise subprocess.TimeoutExpired('fake-child',15)
            with patch.object(m,'validate',return_value=(root/'exe',root/'exefs',root/'private.dll')):
                with patch.object(m.subprocess,'run',side_effect=fake_run):
                    out,ran=m.run(root,root,root,root,root/'public-report.txt')
            self.assertTrue(ran)
            self.assertIn('child_exit_category=WATCHDOG_TIMEOUT',out)
            self.assertIn('result=STARTUP_TIMEOUT_CAPTURED',out)

if __name__=='__main__':unittest.main()
