import pathlib
import tempfile
import unittest
from collections import Counter
from mp4_site_audit import (signed_bits, direct_edge, inbound_refs, local_static_flow,
                             is_indirect_branch, is_indirect_terminal, safe_report, write_report)

BASE = 0x7008000000
NOP = 0xd503201f
RET = 0xd65f03c0
BR_X0 = 0xd61f0000


class AuditTests(unittest.TestCase):
    def test_sign_extension_and_branch_decoding(self):
        self.assertEqual(signed_bits(0x3ffffff, 26), -1)
        self.assertEqual(direct_edge(0x14000002, BASE), ('jump', BASE + 8))
        self.assertEqual(direct_edge(0x17ffffff, BASE), ('jump', BASE - 4))
        self.assertEqual(direct_edge(0x94000002, BASE), ('call', BASE + 8))
        self.assertEqual(direct_edge(0x54000040, BASE), ('conditional', BASE + 8))
        self.assertEqual(direct_edge(0xb4000040, BASE), ('conditional', BASE + 8))
        self.assertEqual(direct_edge(0x36000040, BASE), ('conditional', BASE + 8))
        self.assertIsNone(direct_edge(NOP, BASE))

    def test_direct_reference_census(self):
        self.assertEqual(inbound_refs([0x14000002, NOP, RET], BASE, BASE + 8), Counter(jump=1))

    def test_bounded_flow_jump_skips_site(self):
        words = [0x14000002, NOP, RET]
        result, visited, delta = local_static_flow(words, BASE, BASE + 12, BASE + 4, [BASE])
        self.assertEqual(result, 'NOT_SEEN_IN_BOUNDED_DIRECT_FLOW')
        self.assertEqual(delta, 4)
        self.assertEqual(visited, 2)

    def test_bounded_flow_reaches_site(self):
        words = [0x14000002, NOP, RET]
        result, _, _ = local_static_flow(words, BASE, BASE + 12, BASE + 8, [BASE])
        self.assertEqual(result, 'POSSIBLE_DIRECT_FLOW_TO_SITE')

    def test_indirect_flow_stays_inconclusive(self):
        words = [BR_X0, NOP, RET]
        result, _, _ = local_static_flow(words, BASE, BASE + 12, BASE + 4, [BASE])
        self.assertEqual(result, 'INCONCLUSIVE_INDIRECT_PATHS')
        self.assertTrue(is_indirect_branch(BR_X0))
        self.assertTrue(is_indirect_terminal(RET))

    def test_missing_anchor_not_unreachable(self):
        result, _, _ = local_static_flow([NOP,RET], BASE, BASE + 8, BASE + 4, [])
        self.assertEqual(result, 'NO_ENTRY_ANCHOR')

    def test_report_no_private_values(self):
        d = dict(site={'site': '0x700862a7f0', 'mnemonic':'stg','lift_status':'UNSUPPORTED'},
                 direct_refs=Counter(), relative_ptrs=0, eh_status='AVAILABLE', eh_delta=100,
                 sym_delta=None, preceding_terminal=False, context=[(-1,'nop'),(0,'stg')],
                 bounded_cfg='NOT_SEEN_IN_BOUNDED_DIRECT_FLOW', visited=20, anchor_delta=100,
                 fallback_events=239, fallback_unique=237,
                 fallback_rows=[('main',96,94,5),('sdk',122,122,5),('subsdk0',21,21,5)])
        report=safe_report(d)
        self.assertIn('NOT proof of unreachable', report)
        self.assertIn('stg', report)
        self.assertNotIn('prod.keys', report)
        self.assertNotIn('op_str', report)
        self.assertIn('unique_sites=237', report)

    def test_report_exclusive(self):
        with tempfile.TemporaryDirectory() as tmp:
            p=pathlib.Path(tmp)/'audit.txt'
            write_report(p, 'original')
            with self.assertRaises(Exception):
                write_report(p, 'overwrite')
            self.assertEqual(p.read_text(), 'original')


if __name__ == '__main__':
    unittest.main()
