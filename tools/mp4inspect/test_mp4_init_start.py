"""No game data is required to test 04A control flow and report sanitization."""
import importlib.util
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

mod_path=Path(__file__).with_name('mp4_init_start.py')
spec=importlib.util.spec_from_file_location('mp4_init_start',mod_path)
mod=importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

class InitStartTests(unittest.TestCase):
    def test_parser_accepts_attempt(self):
        stages=['VERSION_VERIFIED','MODULES_MAPPED','LIBRARY_BOUND','KERNEL_DISPATCH_READY',
                'INIT_ENTRY_RESOLVED','MAIN_THREAD_CREATED','MAIN_THREAD_STARTED',
                'GUEST_ENTRY_DISPATCH_RESOLVED','OBSERVATION_WINDOW_COMPLETE']
        self.assertEqual(mod.parse_stages(''.join('stage='+s+'\n' for s in stages)),stages)
    def test_parser_accepts_missing_symbol(self):
        s='stage=VERSION_VERIFIED\nstage=MODULES_MAPPED\nstage=LIBRARY_BOUND\nstage=KERNEL_DISPATCH_READY\nstage=INIT_SYMBOL_MISSING\n'
        self.assertEqual(mod.classify(96,False,mod.parse_stages(s))[0],'INIT_ENTRY_UNRESOLVED')
    def test_parser_rejects_garbage(self):
        for x in ('stage=STARTUP\n','stage=VERSION_VERIFIED\nsecret=C:\\keys\n',
                  'stage=VERSION_VERIFIED','stage=VERSION_VERIFIED\nstage=VERSION_VERIFIED\n',
                  'stage=KERNEL_DISPATCH_READY\n',
                  'stage=VERSION_VERIFIED\nstage=INIT_SYMBOL_MISSING\n'):
            with self.subTest(x=x),self.assertRaises(mod.InitError):mod.parse_stages(x)
    def test_parser_accepts_no_dispatch_after_window(self):
        s=''.join('stage='+x+'\n' for x in ['VERSION_VERIFIED','MODULES_MAPPED','LIBRARY_BOUND',
          'KERNEL_DISPATCH_READY','INIT_ENTRY_RESOLVED','MAIN_THREAD_CREATED','MAIN_THREAD_STARTED',
          'OBSERVATION_WINDOW_COMPLETE'])
        self.assertNotIn('GUEST_ENTRY_DISPATCH_RESOLVED',mod.parse_stages(s))
    def test_parser_accepts_dispatch_race(self):
        s=''.join('stage='+x+'\n' for x in ['VERSION_VERIFIED','MODULES_MAPPED','LIBRARY_BOUND',
          'KERNEL_DISPATCH_READY','INIT_ENTRY_RESOLVED','MAIN_THREAD_CREATED',
          'GUEST_ENTRY_DISPATCH_RESOLVED','MAIN_THREAD_STARTED','OBSERVATION_WINDOW_COMPLETE'])
        self.assertIn('GUEST_ENTRY_DISPATCH_RESOLVED',mod.parse_stages(s))
    def test_attempt_classifies_nonzero(self):
        self.assertEqual(mod.classify(0xc0000005,False,
            ['VERSION_VERIFIED','GUEST_ENTRY_DISPATCH_RESOLVED'])[0],
            'INITIALIZATION_ENTRY_DISPATCH_OBSERVED_BOOT_BLOCKED')
    def test_attempt_classifies_timeout(self):
        self.assertEqual(mod.classify(None,True,
            ['VERSION_VERIFIED','GUEST_ENTRY_DISPATCH_RESOLVED'])[0],
            'INITIALIZATION_ENTRY_DISPATCH_OBSERVED_BOOT_BLOCKED')
    def test_crash_before_dispatch_not_pass(self):
        result=mod.classify(3,False,['VERSION_VERIFIED','MODULES_MAPPED'])
        self.assertEqual(result[0],'STARTUP_CHILD_CRASH')
        self.assertFalse(result[2])
    def test_no_progress_no_pass(self):
        self.assertEqual(mod.classify(0,False,[])[0],'STARTUP_NOT_REACHED')
    def test_public_report_does_not_echo_paths(self):
        s=mod.result_text('C:\\private\\keys', 'C:\\private',process='C:\\private',category='C:\\private')
        self.assertNotIn('C:\\private',s)
        self.assertIn('result=STARTUP_PRECHECK_BLOCKED',s)
    def test_empty_stage_denied(self):
        with self.assertRaises(mod.InitError):mod.parse_stages('')
    def test_normal_play_stays_guarded(self):
        root=mod_path.parents[2]
        version=(root/'runtime/game_addresses.c').read_text(encoding='utf-8')
        self.assertIn('return false;',version)
        main=(root/'runtime/main.c').read_text(encoding='utf-8')
        self.assertIn('if (argc > 1 && !strcmp(argv[1], "--mp4-init-child"))',main)
        self.assertIn('MP4_04A_INIT_CHILD',main)
    def test_launcher_version(self):
        root=mod_path.parents[2]
        launcher=(root/'runtime/ui/launcher.mm').read_text(encoding='utf-8')
        self.assertIn('#define LARECOMP_VERSION "MP4-0.3.0-alpha"',launcher)
    def test_runtime_entry_uses_existing_kernel(self):
        root=mod_path.parents[2]
        main=(root/'runtime/main.c').read_text(encoding='utf-8')
        for item in ('loader_load(argv[2])','kernel_init();','dispatch_init();',
                     'kernel_create_main_thread(start','kernel_run_main(t,',
                     'mp4_04a_mark("MAIN_THREAD_STARTED")'):
            self.assertIn(item,main)

if __name__=='__main__':unittest.main()
