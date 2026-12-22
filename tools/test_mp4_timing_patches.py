"""Synthetic instruction guards and register effects for the two timing hooks."""
import struct
import types
import unittest
import mp4_timing_patches as p
import regpromote


class TimingPatches(unittest.TestCase):
    def test_version_gate(self):
        self.assertEqual(p.patches('sdk',p.BUILD,0),{})
        self.assertEqual(p.patches('main','wrong',0),{})
        self.assertEqual(len(p.patches('main',p.BUILD,0x7000000000)),2)

    def test_words_and_promoted_register(self):
        base=0x7000000000
        image=bytearray(0x2a2540)
        struct.pack_into('<I',image,0x236544,0xbd403260)
        struct.pack_into('<I',image,0x2a2538,0xbd478122)
        g=types.SimpleNamespace(base=base,nso=types.SimpleNamespace(image=image))
        patches=p.patches('main',p.BUILD,base)
        for a,fn in patches.items():
            code=fn(g,a)
            self.assertTrue(fn.same_register_effects_as_original)
            self.assertNotIn('(c)',code)
            self.assertNotIn('nzcv',code)
            self.assertIn('LD32',code)
            image[a-base]^=1
            with self.assertRaises(ValueError): fn(g,a)
            image[a-base]^=1
        code=patches[base+0x236544](g,base+0x236544)
        promoted='\n'.join(regpromote.promote(['void f(Cpu *c) {','FN_ENTER(0);',code,'return;','}']))
        self.assertIn('ea = xr_19 + 0x30ull',promoted)
        self.assertIn('c->v[0] = rt_mp4_realtime_step_bits',promoted)


if __name__=='__main__': unittest.main()
