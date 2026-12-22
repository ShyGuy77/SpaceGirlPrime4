import pathlib
import tempfile
import unittest
from types import SimpleNamespace
from mp4_lift_triage import (exception_code, triage_word, diagnostic_lines,
                             verify_lines, write_report, SAFE_MNEMONIC)


class TriageTests(unittest.TestCase):
    def sample(self):
        return {name: {'generated_functions': 5, 'unsupported_total': (1 if name == 'sdk' else 0),
                       'computed_br_all_labels_fallback': 3,
                       'computed_branch_fallback_unique_sites': 2} for name in ('main','sdk','subsdk0')}

    def test_raw_opcode_never_leaks(self):
        self.assertEqual(exception_code('ldst a83efaaa'), 'UNHANDLED_LOAD_STORE_ENCODING')
        self.assertNotIn('a83efaaa', exception_code('ldst a83efaaa'))

    def test_capstone_operand_not_reported(self):
        decoder = SimpleNamespace(disasm=lambda raw, pc, count=1:
                                  [SimpleNamespace(mnemonic='ldraa', op_str='x1, [secret]')])
        # Single locally decoded word chosen only to force the generic fallback.
        result = triage_word(0x00000000, 0x700862a7f0, 0x7008000000, decoder)
        self.assertEqual(result['mnemonic'], 'ldraa')
        self.assertNotIn('secret', str(result))
        self.assertNotIn('0x00000000', str(result))

    def test_report_remains_metadata_only(self):
        site = dict(site='0x700862a7f0', lift_status='UNSUPPORTED',
                    mnemonic='ldraa',reason_code='UNHANDLED_LOAD_STORE_ENCODING')
        report = diagnostic_lines('update', self.sample(), site)
        self.assertIn('LIFT_001_REQUIRES_IMPLEMENTATION', report)
        self.assertIn('UNHANDLED_LOAD_STORE_ENCODING', report)
        self.assertNotIn('operands=x1', report)

    def test_verify_is_not_lift_acceptance(self):
        rows={n: {'data': {'generated_functions': 4, 'unsupported_total': (1 if n=='sdk' else 0)}} for n in ('main','sdk','subsdk0')}
        report, match=verify_lines('update', rows, {n:True for n in rows}, set())
        self.assertTrue(match)
        self.assertIn('DETERMINISTIC_BUT_LIFT_BLOCKERS_REMAIN', report)
        self.assertNotIn('PASS_FULL_LIFT', report)

    def test_incomplete_verify_is_failure(self):
        report, match=verify_lines('update', {}, {'main': True}, {'sdk'})
        self.assertFalse(match)
        self.assertIn('DETERMINISM_NOT_VERIFIED', report)

    def test_report_never_overwritten(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp)/'report.txt'
            write_report(p, 'first')
            with self.assertRaises(Exception):
                write_report(p, 'second')
            self.assertEqual(p.read_text(), 'first')


if __name__ == '__main__':
    unittest.main()
