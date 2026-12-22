import pathlib
import tempfile
import unittest
from mp4_full_lift import summarize, file_manifest, LiftError, MODULES


class FullLiftTests(unittest.TestCase):
    def row(self, module):
        return {'status':'ok','data':dict(module=module, build_id='abc123',full_generation=True,
             total_text_instructions=1234,instruction_sites_classified=1000,discovered_functions=20,
             generated_functions=20,chunks=2,discovery_rounds=3,unsupported_total=0,
             unsupported_classes={},unsupported_addresses={},jump_tables_resolved=1,
             computed_br_all_labels_fallback=0,indirect_br_dispatch=4)}

    def test_first_pass_not_acceptance(self):
        report=summarize({name:self.row(name) for name in MODULES}, 'update')
        self.assertIn('FIRST_PASS_COMPLETE_REVIEW_REQUIRED',report)
        self.assertIn('instruction_sites_classified=1000/1234',report)
        self.assertNotIn('PASS_FULL_GENERATION_DETERMINISTIC',report)

    def test_determinism_required_for_full_pass(self):
        self.assertIn('PASS_FULL_GENERATION_DETERMINISTIC',summarize({n:self.row(n) for n in MODULES},'update',True))
        self.assertIn('GENERATED_WITH_WARNINGS_OR_BLOCKERS',summarize({n:self.row(n) for n in MODULES},'update',False))

    def test_generator_failure_report_safe(self):
        report=summarize({'main':{'status':'failed'}}, 'update')
        self.assertIn('GENERATOR_FAILURE',report)
        self.assertNotIn('Traceback',report)

    def test_detect_partial_generator(self):
        data=self.row('main');data['data']['generated_functions']=19
        with self.assertRaises(LiftError):
            summarize({'main':data}, 'update')

    def test_file_manifest_deterministic_and_ignores_logs(self):
        with tempfile.TemporaryDirectory() as t:
            p=pathlib.Path(t)
            (p/'main_000.c').write_text('test')
            (p/'main_table.c').write_text('table')
            (p/'generator-private.log').write_text('do not share')
            out=file_manifest(p)
            self.assertEqual(set(out),{'main_000.c','main_table.c'})
            self.assertEqual(out,file_manifest(p))

if __name__ == '__main__':
    unittest.main()
