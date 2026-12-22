import hashlib
import json
from pathlib import Path
import shutil
import struct
import tempfile
import unittest

from mp4_native_abi import (AbiError, pe_metadata, inspect_dll, make_runtime_id,
                            build_entry, prior_objects, report_text)
from mp4_native_compile import compile_single, flags, sha


def pe_fixture(export=True, host=True, identity='abc-def', host_name=b'mp4recomp.exe'):
    blob=bytearray(0x1000)
    blob[:2]=b'MZ'
    struct.pack_into('<I',blob,0x3c,0x80)
    blob[0x80:0x84]=b'PE\0\0'
    struct.pack_into('<H',blob,0x84,0x8664) # machine
    struct.pack_into('<H',blob,0x86,1) # sections
    struct.pack_into('<H',blob,0x94,240) # opt header size
    struct.pack_into('<H',blob,0x96,0x2000) # DLL bit
    opt=0x98
    struct.pack_into('<H',blob,opt,0x20b)
    struct.pack_into('<II',blob,opt+112,0x1100,128 if export else 0)
    if host:
        struct.pack_into('<II',blob,opt+120,0x1200,60)
    sec=opt+240
    blob[sec:sec+8]=b'.rdata\0\0'
    struct.pack_into('<III',blob,sec+8,0x800,0x1000,0x800)
    struct.pack_into('<I',blob,sec+20,0x200)
    ex=0x300
    struct.pack_into('<I',blob,ex+24,1)
    struct.pack_into('<I',blob,ex+32,0x1150)
    struct.pack_into('<I',blob,0x350,0x1160)
    blob[0x360:0x360+len(b'lasgame_tables\0')]=b'lasgame_tables\0'
    if host:
        struct.pack_into('<I',blob,0x400+12,0x1250)
        blob[0x450:0x450+len(host_name)+1]=host_name+b'\0'
    blob[0x550:0x550+len(identity)+1]=identity.encode()+b'\0'
    return bytes(blob)


class ABI03BTests(unittest.TestCase):
    def test_pe_x64_dll_exports_and_imports(self):
        exports,imports=pe_metadata(pe_fixture())
        self.assertIn('lasgame_tables',exports)
        self.assertIn('mp4recomp.exe',imports)

    def test_missing_export_detected(self):
        exports,imports=pe_metadata(pe_fixture(export=False))
        self.assertFalse(exports)
        self.assertIn('mp4recomp.exe',imports)

    def test_missing_host_import_detected(self):
        exports,imports=pe_metadata(pe_fixture(host=False))
        self.assertIn('lasgame_tables',exports)
        self.assertFalse(imports)

    def test_malformed_pe_rejected(self):
        for b in (b'',b'abc',b'MZ'+b'\x00'*1022):
            with self.assertRaises(AbiError):
                pe_metadata(b)

    def test_static_dll_identity_scan(self):
        with tempfile.TemporaryDirectory() as temp:
            path=Path(temp)/'fixture.dll'
            path.write_bytes(pe_fixture())
            ok=inspect_dll(path,'abc-def')
            self.assertTrue(all((ok['export'],ok['host_import'],ok['embedded_id'])))
            self.assertFalse(inspect_dll(path,'abc-wrong')['embedded_id'])
            self.assertEqual((ok['host_module'],ok['host_status']),('mp4recomp.exe','OK'))

    def test_host_program_file_mp4_id1(self):
        # MP4-ID1: the game DLL must import mp4recomp.exe (any case, as Windows compares) and no other .exe; a DLL
        # linked for lasrecomp.exe fails the host check even with a matching embedded identity.
        with tempfile.TemporaryDirectory() as temp:
            path=Path(temp)/'fixture.dll'
            for name,status in ((b'MP4ReCOMP.EXE','OK'),(b'lasrecomp.exe','LEGACY:lasrecomp.exe'),
                                (b'other.exe','OTHER:other.exe')):
                path.write_bytes(pe_fixture(host_name=name))
                got=inspect_dll(path,'abc-def')
                self.assertEqual(got['host_status'],status,name)
                self.assertEqual(got['host_import'],status=='OK',name)
                self.assertTrue(got['embedded_id'] and got['export'])
            path.write_bytes(pe_fixture(host=False))
            got=inspect_dll(path,'abc-def')
            self.assertEqual((got['host_import'],got['host_status'],got['host_module']),(False,'MISSING','NONE'))

    def test_make_uses_real_macro_value(self):
        make=shutil.which('make')
        if not make: self.skipTest('GNU make unavailable')
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            source=root/'source'; source.mkdir()
            (source/'Makefile').write_text('GAMELIB_ID := abcdef0123456789\n')
            out=root/'private';out.mkdir()
            self.assertEqual(make_runtime_id(source,out,make),'abcdef0123456789')
            (out/'abi-id.private.mk').write_text('changed')
            with self.assertRaises(AbiError):
                make_runtime_id(source,out,make)

    def test_entry_id_compiles_and_cache(self):
        clang=shutil.which('clang')
        if not clang: self.skipTest('Clang unavailable')
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp); source=root/'source';source.mkdir()
            (source/'tools').mkdir();(source/'runtime').mkdir()
            (source/'tools/gamelib_entry.c').write_text('const char *mp4_entry_identity = GAMELIB_ID;\n')
            (source/'runtime/gamelib.h').write_text('// header fixture\n')
            out=root/'private';out.mkdir()
            obj,mode=build_entry(clang,source,out,'f00d-ABC123')
            self.assertEqual(mode,'COMPILED')
            self.assertIn(b'f00d-ABC123\0',obj.read_bytes())
            self.assertEqual(build_entry(clang,source,out,'f00d-ABC123')[1],'CACHED')
            self.assertEqual(build_entry(clang,source,out,'f00d-ABC124')[1],'COMPILED')

    def test_object_stamp_integrity_and_tamper(self):
        clang=shutil.which('clang')
        if not clang: self.skipTest('Clang unavailable')
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp); source=root/'source';source.mkdir();(source/'runtime').mkdir()
            for h in ('cpu.h','simd.h','simd_fp.h'):
                (source/'runtime'/h).write_text('/* fixture */\n')
            cs=root/'m.c'; cs.write_text('int mp4_fixture() { return 12; }\n')
            obj=root/'MP4-03A-built/update/obj/main/m.o'
            config=hashlib.sha256((sha(source/'runtime/cpu.h')+sha(source/'runtime/simd.h')+
                        sha(source/'runtime/simd_fp.h')+'\0'.join(flags(source))+str(clang)).encode()).hexdigest()
            self.assertEqual(compile_single(clang,cs,obj,source,config)[0],'compiled')
            self.assertEqual(prior_objects(root,source,[('main',cs)],clang),[obj])
            with obj.open('ab') as f:f.write(b'tampered')
            with self.assertRaises(AbiError):
                prior_objects(root,source,[('main',cs)],clang)

    def test_report_excludes_private_details(self):
        report=report_text('ABI_STATIC_BLOCKER',{'objects':813},'ENTRY_COMPILE_FAILED')
        self.assertIn('ABI_STATIC_BLOCKER',report)
        self.assertIn('BLOCKED_BY_UNIMPLEMENTED_MP4_GAME_VERSION_SELECTION',report)
        self.assertNotIn('Traceback',report)
        self.assertNotIn('D:\\',report)


if __name__=='__main__': unittest.main()
