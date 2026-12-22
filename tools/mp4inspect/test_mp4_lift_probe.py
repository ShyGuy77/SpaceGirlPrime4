"""Synthetic-only checks. No games or copyrighted data required."""
import unittest
from mp4_lift_probe import positions, classify_unsupported, sample_text, dyn_symbols


class TestLiftProbe(unittest.TestCase):
    def test_positions_deterministic_and_bounded(self):
        a = positions(100000, 12000)
        self.assertEqual(a, positions(100000, 12000))
        self.assertLessEqual(len(a), 12000)
        self.assertEqual(a[0], 0)
        self.assertEqual(a[-1], 99999)
        self.assertEqual(len(a), len(set(a)))

    def test_fully_covered_small_text(self):
        self.assertEqual(positions(12, 20), list(range(12)))

    def test_lifter_samples_no_game_code(self):
        import struct
        words = [0xd503201f, 0xd65f03c0, 0x14000000, 0x0]
        image = b''.join(struct.pack('<I', w) for w in words)
        verified = {'segments': [('text', 0, len(image))]}
        count, n, kinds, failed, samples = sample_text(image, verified, 0x7000000000, 100)
        self.assertEqual((count,n),(4,4))
        self.assertEqual(kinds['ret'], 1)
        self.assertEqual(kinds['b'], 1)
        self.assertEqual(kinds['trap'], 1)
        self.assertFalse(failed)
        self.assertFalse(samples)

    def test_symbol_census_synthetic(self):
        import struct
        image = bytearray(0x400)
        struct.pack_into('<I', image, 4, 0x20)
        image[0x20:0x24] = b'MOD0'
        struct.pack_into('<i', image, 0x24, 0x60)  # dynamic at 0x80
        for i, (tag, val) in enumerate(((4,0x100),(5,0x140),(6,0x180),(0,0))):
            struct.pack_into('<QQ', image, 0x80+16*i, tag, val)
        struct.pack_into('<II', image, 0x100, 1, 3)  # ELF hash table, 3 symbols
        image[0x140:0x145] = b'\0A\0B\0'
        struct.pack_into('<IBBH', image, 0x180+24, 1, 0, 0, 0) # import A
        struct.pack_into('<IBBH', image, 0x180+48, 3, 0, 0, 1) # export B
        imports, exports = dyn_symbols(image)
        self.assertEqual(imports, {b'A'})
        self.assertEqual(exports, {b'B'})

    def test_sanitize_unsupported(self):
        self.assertEqual(classify_unsupported('CAS / CASP'), 'CAS_CASP')
        self.assertEqual(classify_unsupported('ldst 5a1029ff'), 'LOAD_STORE')


if __name__ == '__main__':
    unittest.main()
