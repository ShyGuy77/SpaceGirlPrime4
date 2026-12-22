#!/usr/bin/env python3
"""Unit tests for PERF2-01: O1 pipeline promotion, manifest/ID/PE validation, and fresh-setup support."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import mp4_native_opt
import mp4_prepare


def make_fake_x64_dll(identity: str, export_name: bytes = b'lasgame_tables',
                      import_name: bytes = b'mp4recomp.exe') -> bytes:
    """Build a minimal synthetic PE32+ x64 DLL with one section holding export, import, and embedded identity."""
    # Section raw data layout at RVA 0x1000, file offset 0x200
    sec = bytearray(0x400)
    # Strings at RVA 0x1200..
    exp_str_off = 0x200
    sec[exp_str_off:exp_str_off + len(export_name) + 1] = export_name + b'\0'
    imp_str_off = 0x240
    sec[imp_str_off:imp_str_off + len(import_name) + 1] = import_name + b'\0'
    id_off = 0x280
    id_bytes = identity.encode('ascii') + b'\0'
    sec[id_off:id_off + len(id_bytes)] = id_bytes

    # Export directory at RVA 0x1000 (offset 0x000), 40 bytes
    # names_n at +24, name_table_rva at +32
    struct.pack_into('<I', sec, 0x000 + 24, 1)
    struct.pack_into('<I', sec, 0x000 + 32, 0x1040)
    # Name pointer table at RVA 0x1040 (offset 0x040)
    struct.pack_into('<I', sec, 0x040, 0x1000 + exp_str_off)

    # Import directory at RVA 0x1080 (offset 0x080): one 20-byte descriptor + 20-byte zero terminator
    struct.pack_into('<I', sec, 0x080 + 12, 0x1000 + imp_str_off)

    # DOS + PE headers in first 0x200 bytes
    hdr = bytearray(0x200)
    hdr[0:2] = b'MZ'
    pe = 0x80
    struct.pack_into('<I', hdr, 0x3c, pe)
    hdr[pe:pe + 4] = b'PE\0\0'
    struct.pack_into('<H', hdr, pe + 4, 0x8664)       # Machine: AMD64
    struct.pack_into('<H', hdr, pe + 6, 1)            # NumberOfSections
    struct.pack_into('<H', hdr, pe + 20, 0xF0)        # SizeOfOptionalHeader
    struct.pack_into('<H', hdr, pe + 22, 0x2022)      # Characteristics: DLL | EXECUTABLE | LARGE_ADDRESS_AWARE

    opt = pe + 24
    struct.pack_into('<H', hdr, opt, 0x20b)           # PE32+
    struct.pack_into('<I', hdr, opt + 108, 16)        # NumberOfRvaAndSizes
    directory = opt + 112
    struct.pack_into('<II', hdr, directory, 0x1000, 40)      # Export dir RVA, size
    struct.pack_into('<II', hdr, directory + 8, 0x1080, 40)  # Import dir RVA, size

    sectab = opt + 0xF0
    hdr[sectab:sectab + 8] = b'.rdata\0\0'
    struct.pack_into('<I', hdr, sectab + 8, len(sec))   # VirtualSize
    struct.pack_into('<I', hdr, sectab + 12, 0x1000)    # VirtualAddress
    struct.pack_into('<I', hdr, sectab + 16, len(sec))  # SizeOfRawData
    struct.pack_into('<I', hdr, sectab + 20, 0x200)     # PointerToRawData

    return bytes(hdr + sec)


class Perf201Tests(unittest.TestCase):
    def _write_dll_bundle(self, tmp: Path, identity: str, opt: str = 'O1', flags=None,
                          result: str = 'LINKED_NOT_YET_RUN', tamper_sha: bool = False,
                          import_name: bytes = b'mp4recomp.exe'):
        dll = tmp / 'lasgame-qa001-o1.dll'
        blob = make_fake_x64_dll(identity, import_name=import_name)
        dll.write_bytes(blob)
        digest = hashlib.sha256(blob).hexdigest()
        if tamper_sha:
            digest = '0' * 64
        Path(str(dll) + '.id').write_text(identity + '\n', encoding='ascii')
        meta = {
            'opt': opt,
            'flags': flags if flags is not None else [f'-{opt}', '-fPIC'],
            'compiler': 'clang 20',
            'config_digest': 'abc123',
            'identity': identity,
            'inputs': {'inputs_sha256': 'def456'},
            'dll': {'name': dll.name, 'bytes': len(blob), 'sha256': digest},
            'result': result,
        }
        Path(str(dll) + '.build.json').write_text(json.dumps(meta), encoding='utf-8')
        return dll

    def test_validate_accepted_o1_dll_passes(self):
        want = 'dcd203f3ea4fb0e2-8275FBE1EC5191C2'
        with tempfile.TemporaryDirectory() as td:
            dll = self._write_dll_bundle(Path(td), want, opt='O1')
            res = mp4_prepare.validate_accepted_dll(dll, want)
            self.assertIsNotNone(res)
            self.assertEqual(res['identity'], want)
            self.assertEqual(res['opt'], 'O1')
            self.assertTrue(res['static_checks']['export'])
            self.assertTrue(res['static_checks']['host_import'])
            self.assertTrue(res['static_checks']['embedded_id'])

    def test_validate_rejects_mismatched_id(self):
        old_id = '351606414b52284f-8275FBE1EC5191C2'
        want = 'dcd203f3ea4fb0e2-8275FBE1EC5191C2'
        with tempfile.TemporaryDirectory() as td:
            dll = self._write_dll_bundle(Path(td), old_id, opt='O1')
            self.assertIsNone(mp4_prepare.validate_accepted_dll(dll, want))

    def test_validate_rejects_o0_manifest(self):
        want = 'dcd203f3ea4fb0e2-8275FBE1EC5191C2'
        with tempfile.TemporaryDirectory() as td:
            dll = self._write_dll_bundle(Path(td), want, opt='O0')
            self.assertIsNone(mp4_prepare.validate_accepted_dll(dll, want))

    def test_validate_rejects_sha_mismatch(self):
        want = 'dcd203f3ea4fb0e2-8275FBE1EC5191C2'
        with tempfile.TemporaryDirectory() as td:
            dll = self._write_dll_bundle(Path(td), want, opt='O1', tamper_sha=True)
            self.assertIsNone(mp4_prepare.validate_accepted_dll(dll, want))

    def test_opt_levels_include_explicit_o0_recovery(self):
        self.assertIn('O0', mp4_native_opt.OPT_LEVELS)
        self.assertEqual(mp4_native_opt.OPT_LEVELS['O0'], ['-O0'])
        self.assertEqual(mp4_native_opt.OPT_LEVELS['O1'], ['-O1'])

    def test_verify_identity_allows_fresh_setup_without_legacy_o0(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / 'private'
            src = Path(td) / 'source'
            gen = root / 'QA001-generated' / 'update'
            out = root / 'QA001-O1' / 'update'
            (gen / 'main').mkdir(parents=True)
            (src / 'tools' / 'mp4inspect').mkdir(parents=True)
            out.mkdir(parents=True)
            (gen / 'main' / 'main_build_id.txt').write_text('8275fbe1ec5191c2000000000000000000000000\n', encoding='ascii')
            (src / 'tools' / 'mp4inspect' / 'build_registry.json').write_text(
                json.dumps({'update': {'main': '8275fbe1ec5191c2000000000000000000000000'}}), encoding='utf-8')
            with mock.patch.object(mp4_native_opt, 'make_runtime_id', return_value='dcd203f3ea4fb0e2'):
                ident, o0 = mp4_native_opt.verify_identity(root, src, out, 'make', gen_dir=gen, allow_id_change=True)
                self.assertEqual(ident, 'dcd203f3ea4fb0e2-8275FBE1EC5191C2')
                self.assertIsNone(o0)
                with self.assertRaises(mp4_native_opt.OptError):
                    mp4_native_opt.verify_identity(root, src, out, 'make', gen_dir=gen, allow_id_change=False)

    def test_validate_rejects_dll_linked_for_old_program_file(self):
        # MP4-ID1: same identity, same build manifest, but linked for lasrecomp.exe (or another .exe): not accepted.
        want = '752a55f3b820c47b-8275FBE1EC5191C2'
        with tempfile.TemporaryDirectory() as td:
            for name in (b'lasrecomp.exe', b'other.exe'):
                sub = Path(td) / name.decode(); sub.mkdir()
                dll = self._write_dll_bundle(sub, want, import_name=name)
                self.assertIsNone(mp4_prepare.validate_accepted_dll(dll, want), name)
            sub = Path(td) / 'upper'; sub.mkdir()
            dll = self._write_dll_bundle(sub, want, import_name=b'MP4RECOMP.EXE')
            self.assertIsNotNone(mp4_prepare.validate_accepted_dll(dll, want))

    def test_wrong_abi_id_rejected_even_for_the_new_program_file(self):
        # MP4-ID1 negative: the program file is right but the identity (ABI / game version) is not.
        with tempfile.TemporaryDirectory() as td:
            dll = self._write_dll_bundle(Path(td), 'dcd203f3ea4fb0e2-8275FBE1EC5191C2')
            self.assertIsNone(mp4_prepare.validate_accepted_dll(dll, '752a55f3b820c47b-8275FBE1EC5191C2'))

    def test_id1_root_keeps_perf2c_pair_for_rollback(self):
        self.assertEqual(str(mp4_prepare.DLL_REL).replace('\\','/'), 'ID1-RT-O1/update/lasgame-id1-rt-o1.dll')
        self.assertEqual(str(mp4_prepare.CACHE_OBJ_RELS[0]).replace('\\','/'), 'PERF2C-RT-O1/update/obj')
        with tempfile.TemporaryDirectory() as td:
            private = Path(td); want = '752a55f3b820c47b-8275FBE1EC5191C2'
            perf2c = private / 'PERF2C-RT-O1/update'; perf2c.mkdir(parents=True)
            self._write_dll_bundle(perf2c, want, import_name=b'lasrecomp.exe')
            # The accepted PERF2c DLL (linked for lasrecomp.exe) is not this program's DLL: Prepare must relink.
            self.assertFalse(mp4_prepare.has_dll(private, want))

    def test_perf2c_roots_preserve_legacy_generation_and_select_matching_o1(self):
        self.assertEqual(str(mp4_prepare.GEN_REL).replace('\\','/'), 'PERF2C-RT-generated/update')
        with tempfile.TemporaryDirectory() as td:
            private=Path(td)
            legacy=private/'QA001-O1/update';legacy.mkdir(parents=True)
            self._write_dll_bundle(legacy,'dcd203f3ea4fb0e2-8275FBE1EC5191C2')
            want='752a55f3b820c47b-8275FBE1EC5191C2'
            self.assertFalse(mp4_prepare.has_dll(private,want))
            current=(private/mp4_prepare.DLL_REL).parent;current.mkdir(parents=True)
            old=self._write_dll_bundle(current,want)
            dest=private/mp4_prepare.DLL_REL
            # Bundle helper also serves the historical tests; move this fixture to the release name.
            for suffix in ('','.id','.build.json'):
                Path(str(old)+suffix).rename(Path(str(dest)+suffix))
            self.assertTrue(mp4_prepare.has_dll(private,want))
            self.assertFalse(mp4_prepare.has_dll(private,'dcd203f3ea4fb0e2-8275FBE1EC5191C2'))

    def test_prepare_reuses_current_pair_without_generation_or_compile(self):
        with tempfile.TemporaryDirectory() as td:
            ws=Path(td);(ws/'source/tools/mp4inspect').mkdir(parents=True)
            private=ws/'local-private/MP4-fixture';out=(private/mp4_prepare.DLL_REL).parent
            out.mkdir(parents=True);want='752a55f3b820c47b-8275FBE1EC5191C2'
            old=self._write_dll_bundle(out,want);dest=private/mp4_prepare.DLL_REL
            for suffix in ('','.id','.build.json'):Path(str(old)+suffix).rename(Path(str(dest)+suffix))
            pointer=ws/'candidate/mp4-game.txt';pointer.parent.mkdir()
            with mock.patch.object(mp4_prepare,'make_env',return_value=('clang','make')), \
                 mock.patch.object(mp4_prepare,'expected_identity',return_value=want), \
                 mock.patch.object(mp4_prepare,'find_private',return_value=private), \
                 mock.patch.object(mp4_prepare,'game_ready',return_value=True), \
                 mock.patch.object(mp4_prepare,'run_private_tool') as tool:
                self.assertEqual(mp4_prepare.run(ws,None,ws/'status.txt',pointer),0)
                tool.assert_not_called()
            self.assertEqual(pointer.read_text(encoding='utf-8').splitlines()[1],str(dest))
            selected=json.loads((ws/'stage/MP4-UI-02/selected-dll-receipt.json').read_text(encoding='utf-8'))
            self.assertEqual(selected['milestone'],'ID1')
            self.assertEqual(selected['host_module'],'mp4recomp.exe')
            self.assertEqual(selected['static_checks']['host_status'],'OK')
            self.assertEqual(selected['identity'],want)

    def test_prepare_relinks_old_host_dll_from_perf2c_objects(self):
        # MP4-ID1: the PERF2c DLL (lasrecomp.exe) exists with its objects; Prepare reuses the validated generated C and
        # relinks from the PERF2c objects into the ID1 folder, leaving the PERF2c files exactly as they were.
        with tempfile.TemporaryDirectory() as td:
            ws=Path(td);(ws/'source/tools/mp4inspect').mkdir(parents=True)
            private=ws/'local-private/MP4-fixture';want='752a55f3b820c47b-8275FBE1EC5191C2'
            perf2c=private/'PERF2C-RT-O1/update';(perf2c/'obj/main').mkdir(parents=True);(perf2c/'obj/main/c0.o').write_bytes(b'o')
            old=self._write_dll_bundle(perf2c,want,import_name=b'lasrecomp.exe')
            before={p.name:p.read_bytes() for p in perf2c.iterdir() if p.is_file()}
            (private/mp4_prepare.GEN_REL).mkdir(parents=True);calls=[]
            def run_tool(cmd,*args,**kwargs):
                values=list(map(str,cmd));calls.append(values)
                out=Path(values[values.index('--out-dir')+1]);out.mkdir(parents=True,exist_ok=True)
                made=self._write_dll_bundle(out,want);dest=private/mp4_prepare.DLL_REL
                for suffix in ('','.id','.build.json'):Path(str(made)+suffix).rename(Path(str(dest)+suffix))
                return True
            pointer=ws/'candidate/mp4-game.txt';pointer.parent.mkdir()
            with mock.patch.object(mp4_prepare,'make_env',return_value=('clang','make')), \
                 mock.patch.object(mp4_prepare,'expected_identity',return_value=want), \
                 mock.patch.object(mp4_prepare,'find_private',return_value=private), \
                 mock.patch.object(mp4_prepare,'game_ready',return_value=True), \
                 mock.patch.object(mp4_prepare,'validate_generation_dir',return_value=([1]*813,{})), \
                 mock.patch.object(mp4_prepare,'run_private_tool',side_effect=run_tool):
                self.assertEqual(mp4_prepare.run(ws,None,ws/'status.txt',pointer),0)
            self.assertEqual(len(calls),1)  # (no generation: only the compile/link step, all objects reused)
            self.assertIn('mp4_native_opt.py',calls[0][2])
            self.assertEqual(calls[0][calls[0].index('--cache-from')+1],str(perf2c/'obj'))
            self.assertEqual(pointer.read_text(encoding='utf-8').splitlines()[1],str(private/mp4_prepare.DLL_REL))
            self.assertEqual({p.name:p.read_bytes() for p in perf2c.iterdir() if p.is_file()},before)

    def test_prepare_fresh_generation_uses_new_roots_and_legacy_object_cache(self):
        with tempfile.TemporaryDirectory() as td:
            ws=Path(td);(ws/'source/tools/mp4inspect').mkdir(parents=True)
            private=ws/'local-private/MP4-fixture';private.mkdir(parents=True)
            legacy=private/'QA001-generated/update/main';legacy.mkdir(parents=True)
            marker=legacy/'legacy.c';marker.write_text('preserve',encoding='ascii')
            (private/mp4_prepare.CACHE_OBJ_RELS[1]).mkdir(parents=True)  # (QA001 objects only)
            (private/mp4_prepare.CACHE_OBJ_RELS[1]/'c0.o').write_bytes(b'o')
            (private/mp4_prepare.CACHE_OBJ_RELS[0]).mkdir(parents=True)  # (AUD01-017: an empty PERF2C folder is skipped)
            want='752a55f3b820c47b-8275FBE1EC5191C2';calls=[]
            def run_tool(cmd,*args,**kwargs):
                values=list(map(str,cmd));calls.append(values)
                out=Path(values[values.index('--out-dir')+1]);out.mkdir(parents=True,exist_ok=True)
                if 'mp4_native_opt.py' in values[2]:
                    old=self._write_dll_bundle(out,want);dest=private/mp4_prepare.DLL_REL
                    for suffix in ('','.id','.build.json'):Path(str(old)+suffix).rename(Path(str(dest)+suffix))
                return True
            with mock.patch.object(mp4_prepare,'make_env',return_value=('clang','make')), \
                 mock.patch.object(mp4_prepare,'expected_identity',return_value=want), \
                 mock.patch.object(mp4_prepare,'find_private',return_value=private), \
                 mock.patch.object(mp4_prepare,'game_ready',return_value=True), \
                 mock.patch.object(mp4_prepare,'validate_generation_dir',return_value=([1]*813,{})), \
                 mock.patch.object(mp4_prepare,'run_lift',side_effect=lambda cmd,*a:run_tool(cmd)), \
                 mock.patch.object(mp4_prepare,'run_private_tool',side_effect=run_tool):
                self.assertEqual(mp4_prepare.run(ws,None,ws/'status.txt',None),0)
            self.assertEqual(len(calls),2)
            self.assertEqual(calls[0][calls[0].index('--out-dir')+1],str(private/mp4_prepare.GEN_REL))
            self.assertEqual(calls[1][calls[1].index('--cache-from')+1],str(private/mp4_prepare.CACHE_OBJ_RELS[1]))
            self.assertEqual(marker.read_text(encoding='ascii'),'preserve')

    # Run 206: the lift's progress, the installation's game-folder rule and what a refused folder held
    def test_run_lift_reports_module_progress(self):
        with tempfile.TemporaryDirectory() as td:
            td=Path(td);fake=td/'lift.py';status=td/'s/status.txt';status.parent.mkdir()
            fake.write_text("print('[02B] update/main: running FULL generator...')\nprint('  main: 50/100 functions, 3 files')\n"
                            "print('  sdk: 10/10 functions, 1 files')\nprint('  subsdk0: 1/4 functions, 1 files')\n",encoding='ascii')
            seen=[]
            real=mp4_prepare.status
            def spy(f,stage,detail='',done=0,total=0):
                seen.append((stage,done,total));real(f,stage,detail,done,total)
            with mock.patch.object(mp4_prepare,'status',side_effect=spy):
                self.assertTrue(mp4_prepare.run_lift([sys.executable,'-B',fake],td/'p/lift.log',td,status))
            self.assertEqual(seen,[('GENERATING_CODE',0,3000),('GENERATING_CODE',500,3000),('GENERATING_CODE',2000,3000),
                                   ('GENERATING_CODE',2250,3000)])
            self.assertIn(b'50/100',(td/'p/lift.log').read_bytes())
            self.assertIn('units_done=2250',status.read_text(encoding='ascii'))

    def test_install_game_folder_may_hold_the_installation_and_other_files(self):
        with tempfile.TemporaryDirectory() as td:
            games=Path(td).resolve()/'Games';inst=games/'MP4ReCOMP';(inst/'prepare/src').mkdir(parents=True)
            layout=mp4_prepare.Layout(install=inst)
            for n in ('base.xci','update.nsp','prod.keys','notes.txt','title.keys'):(games/n).write_bytes(b'x')
            (games/'Other game').mkdir();(games/'Other game/other.nsp').write_bytes(b'x')
            self.assertEqual(mp4_prepare.game_folder(layout,games),games)
            for bad in (inst,inst/'prepare'):
                with self.assertRaises(mp4_prepare.PipelineError) as e:mp4_prepare.game_folder(layout,bad)
                self.assertEqual(str(e.exception),'UNSAFE_GAME_FOLDER_LOCATION')
            xci,nsp,keys=mp4_prepare.chosen_packages(games)
            self.assertEqual((xci.name,nsp.name,keys.name),('base.xci','update.nsp','prod.keys'))
            calls=[]
            def popen(args,**kw):
                calls.append(args);raise OSError('stop here')
            with mock.patch.object(mp4_prepare,'find_tool',return_value=Path('zaimport.exe')), \
                 mock.patch.object(mp4_prepare.subprocess,'Popen',side_effect=popen), \
                 mock.patch.object(mp4_prepare,'status'):
                with self.assertRaises(OSError):mp4_prepare.import_romfs(layout,games,inst/'prepare/game',Path(td)/'s.txt')
            self.assertEqual([Path(a).name for a in calls[0][3:]],['prod.keys','game','base.xci','update.nsp'])

    def test_busy_status_file_skips_progress_but_not_results(self):  # (Run 208)
        busy=PermissionError(13,'Access is denied')
        with tempfile.TemporaryDirectory() as td, \
             mock.patch.object(mp4_prepare,'_status_write_04e',side_effect=busy), \
             mock.patch.object(mp4_prepare,'note') as note:
            mp4_prepare.status(Path(td)/'s.txt','GENERATING_CODE',done=5,total=3000)
            self.assertIn('skipped one progress update',note.call_args[0][0])
            for stage in ('READY','BLOCKED'):
                with self.assertRaises(PermissionError):mp4_prepare.status(Path(td)/'s.txt',stage)

    def test_refused_game_folder_says_what_it_found(self):
        with tempfile.TemporaryDirectory() as td:
            g=Path(td);[(g/n).write_bytes(b'x') for n in ('a.xci','b.nsp','c.nsp','prod.keys')]
            lines=[]
            with mock.patch.object(mp4_prepare,'note',side_effect=lines.append):
                with self.assertRaises(mp4_prepare.PipelineError) as e:mp4_prepare.chosen_packages(g)
            self.assertEqual(str(e.exception),'NEED_ONE_XCI_ONE_NSP_AND_PROD_KEYS')
            self.assertIn('.nsp x2 (b.nsp, c.nsp)',lines[0])

    def test_workspace_game_folder_rule_unchanged(self):
        with tempfile.TemporaryDirectory() as td:
            ws=Path(td).resolve();(ws/'source/tools').mkdir(parents=True);(ws/'preview').mkdir()
            layout=mp4_prepare.Layout(workspace=ws)
            with self.assertRaises(mp4_prepare.PipelineError) as e:mp4_prepare.game_folder(layout,ws)
            self.assertEqual(str(e.exception),'UNSAFE_GAME_FOLDER_LOCATION')


if __name__ == '__main__':
    unittest.main()
