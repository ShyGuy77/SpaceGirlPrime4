#!/usr/bin/env python3
"""REL-01D: automated unit & integration tests for installation reliability (selection preflight, relocation,
repair, rebuild, interruption recovery, safe discard, and legacy REL-01C migration)."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import mp4_bundle
import mp4_container
import mp4_native_opt
import mp4_prepare
import mp4_standalone
from mp4_launcher_pipeline import PipelineError


def sha_bytes(b):
    return hashlib.sha256(b).hexdigest()


def make_fake_install(root: Path, *, want_id='752a55f3b820c47b-8275FBE1EC5191C2'):
    """Create a minimal standalone install tree for isolated reliability testing."""
    (root / 'prepare' / 'src' / 'tools' / 'mp4inspect').mkdir(parents=True)
    (root / 'prepare' / 'src' / 'runtime').mkdir(parents=True)
    (root / 'prepare' / 'src' / 'build' / 'mp4-id1').mkdir(parents=True)
    (root / 'prepare' / 'status').mkdir(parents=True)
    (root / 'prepare' / 'work').mkdir(parents=True)
    (root / 'tools' / 'python').mkdir(parents=True)
    (root / 'tools' / 'llvm' / 'bin').mkdir(parents=True)

    for h in ('cpu.h', 'simd.h', 'simd_fp.h', 'gamelib.h'):
        (root / 'prepare' / 'src' / 'runtime' / h).write_text(f'// {h}\n', encoding='utf-8')
    (root / 'prepare' / 'src' / 'tools' / 'gamelib_entry.c').write_text('int x;\n', encoding='utf-8')
    implib = root / 'prepare' / 'src' / 'build' / 'mp4-id1' / 'mp4recomp.dll.a'
    implib.write_bytes(b'FAKE-IMPLIB')
    exe = root / 'mp4recomp.exe'
    exe.write_bytes(b'MZ-FAKE-EXE')
    (root / 'mp4recomp.exe.gamelib-id.json').write_text(json.dumps({
        'schema': 1, 'identity': want_id, 'exe_sha256': sha_bytes(b'MZ-FAKE-EXE'),
    }), encoding='utf-8')

    gamelib_srcs = ['runtime/cpu.h']
    genflags = '-O1'
    gid = hashlib.sha256((root / 'prepare' / 'src' / 'runtime' / 'cpu.h').read_bytes() + (genflags + '\n').encode()).hexdigest()[:16]
    files = {
        'runtime/cpu.h': mp4_bundle.sha_file(root / 'prepare' / 'src' / 'runtime' / 'cpu.h'),
        'build/mp4-id1/mp4recomp.dll.a': mp4_bundle.sha_file(implib),
    }
    (root / 'prepare' / 'manifest.json').write_text(json.dumps({
        'kind': mp4_bundle.KIND, 'version': mp4_bundle.VERSION, 'standalone': 1,
        'gamelib_srcs': gamelib_srcs, 'genflags': genflags, 'gamelib_id': gid,
        'program_identity': want_id, 'files': files,
    }), encoding='utf-8')
    return mp4_prepare.Layout(install=root)


def make_fake_modules():
    blobs = {
        'main': b'MAIN-110-BLOB',
        'subsdk0': b'SUBSDK0-110-BLOB',
        'sdk': b'SDK-110-BLOB',
        'rtld': b'RTLD-110-BLOB',
        'main.npdm': b'NPDM-110-BLOB',
    }
    hashes = {k: sha_bytes(v) for k, v in blobs.items()}
    romfs = b'FAKE-ROMFS-110-DATA' * 32
    return blobs, hashes, romfs, len(romfs), sha_bytes(romfs)


def write_extracted(folder: Path, blobs, romfs):
    (folder / 'exefs').mkdir(parents=True, exist_ok=True)
    for name, data in blobs.items():
        (folder / 'exefs' / name).write_bytes(data)
    (folder / 'romfs.bin').write_bytes(romfs)


def make_encrypted_nsp(path: Path):
    """Minimal PFS0 containing an encrypted (non-NCA3) .nca file."""
    name = b'prog.nca\0'
    nca = b'\xAA' * 0x1000
    head = struct.pack('<4sIII', b'PFS0', 1, len(name), 0)
    entry = struct.pack('<QQII', 0, len(nca), 0, 0)
    path.write_bytes(head + entry + name + nca)


class Rel01DReliabilityTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='rel01d-test-'))
        self.blobs, self.hashes, self.romfs, self.img_size, self.img_hash = make_fake_modules()
        self.patches = [
            mock.patch.object(mp4_standalone, 'MODULES', self.hashes),
            mock.patch.object(mp4_standalone, 'IMAGE_SIZE', self.img_size),
            mock.patch.object(mp4_standalone, 'IMAGE_HASH', self.img_hash),
            mock.patch.object(mp4_standalone, 'BUILD_HEADROOM', 1024),
        ]
        for p in self.patches:
            p.start()

    def tearDown(self):
        for p in reversed(self.patches):
            p.stop()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_preflight_extracted_and_single_nested_subfolder(self):
        inst = self.tmp / 'inst'
        layout = make_fake_install(inst)
        nested = self.tmp / 'outer' / 'MP4-v1.1.0'
        write_extracted(nested, self.blobs, self.romfs)

        # Direct selection
        res1 = mp4_standalone.preflight(layout, nested, want_id='id', validate_dll_fn=lambda *a: None)
        self.assertTrue(res1['ok'])
        self.assertEqual(res1['input_kind'], 'extracted')

        # Single unambiguous subfolder selection
        res2 = mp4_standalone.preflight(layout, self.tmp / 'outer', want_id='id', validate_dll_fn=lambda *a: None)
        self.assertTrue(res2['ok'])
        self.assertEqual(res2['input_kind'], 'extracted')

    def test_preflight_unsafe_location_and_encrypted_public_vs_private(self):
        inst = self.tmp / 'inst'
        layout = make_fake_install(inst)
        inside = inst / 'mygame'
        write_extracted(inside, self.blobs, self.romfs)
        res_unsafe = mp4_standalone.preflight(layout, inside, want_id='id', validate_dll_fn=lambda *a: None)
        self.assertFalse(res_unsafe['ok'])
        self.assertEqual(res_unsafe['category'], 'UNSAFE_GAME_FOLDER_LOCATION')

        enc_dir = self.tmp / 'enc'
        enc_dir.mkdir()
        make_encrypted_nsp(enc_dir / 'base.nsp')
        make_encrypted_nsp(enc_dir / 'update.nsp')

        # Encrypted packages without prod.keys -> PROD_KEYS_NOT_FOUND (no private tool required)
        res_nokeys = mp4_standalone.preflight(layout, enc_dir, want_id='id', validate_dll_fn=lambda *a: None)
        self.assertFalse(res_nokeys['ok'])
        self.assertEqual(res_nokeys['category'], 'PROD_KEYS_NOT_FOUND')

        # Invalid prod.keys (missing header_key) -> KEYS_INVALID up front in preflight
        (enc_dir / 'prod.keys').write_text('not_valid_keys = 1234\n', encoding='utf-8')
        res_badkeys = mp4_standalone.preflight(layout, enc_dir, want_id='id', validate_dll_fn=lambda *a: None)
        self.assertFalse(res_badkeys['ok'])
        self.assertEqual(res_badkeys['category'], 'KEYS_INVALID')

    def test_canonical_stage_reuse_repair_and_corruption_detection(self):
        inst = self.tmp / 'inst'
        layout = make_fake_install(inst)
        src = self.tmp / 'game_src'
        write_extracted(src, self.blobs, self.romfs)
        statuses = []
        work, game, kind = mp4_standalone.stage_with_kind(layout, src, lambda *a, **kw: statuses.append(a), mode='prepare')
        self.assertEqual(kind, 'extracted')
        self.assertEqual(game.resolve(), (inst / 'prepare' / 'game').resolve())
        self.assertTrue((inst / 'prepare' / 'game' / '.verified.json').is_file())
        self.assertEqual(work.resolve(), (inst / 'prepare' / 'work' / 'active').resolve())

        # Rebuild without --selected reuses canonical prepare/game/ without copying again
        statuses.clear()
        work2, game2, kind2 = mp4_standalone.stage_with_kind(layout, None, lambda *a, **kw: statuses.append(a), mode='rebuild')
        self.assertEqual(kind2, 'staged_local')
        self.assertEqual(statuses, [])  # did not re-run write_image

        # Repair with full hash detects silent romfs.bin corruption!
        rom = inst / 'prepare' / 'game' / 'romfs.bin'
        bad = bytearray(rom.read_bytes())
        bad[10] ^= 0xFF
        rom.write_bytes(bytes(bad))
        with self.assertRaises(PipelineError) as ctx:
            mp4_standalone.stage_with_kind(layout, None, lambda *a, **kw: None, mode='repair')
        self.assertEqual(str(ctx.exception), 'GAME_DATA_DAMAGED')

        # Repair with --selected re-stages clean romfs.bin and fixes corruption
        work3, game3, kind3 = mp4_standalone.stage_with_kind(layout, src, lambda *a, **kw: None, mode='repair')
        self.assertEqual(kind3, 'extracted')
        self.assertTrue(mp4_standalone.verify_staged_game(game3, full_romfs_hash=True))

    def test_legacy_rel01c_adoption_and_stale_cleanup(self):
        inst = self.tmp / 'inst'
        layout = make_fake_install(inst)
        old_fresh = inst / 'prepare' / 'work' / 'fresh-abc123'
        write_extracted(old_fresh / 'game', self.blobs, self.romfs)
        orphan = inst / 'prepare' / 'work' / 'fresh-orphan'
        orphan.mkdir(parents=True)
        (orphan / 'junk.bin').write_bytes(b'1234')

        self.assertTrue(mp4_standalone.adopt_legacy_game(layout))
        self.assertTrue(mp4_standalone.verify_staged_game(layout.game, full_romfs_hash=True))
        mp4_standalone.cleanup_stale_work(layout, keep_active=True)
        self.assertFalse(old_fresh.exists())
        self.assertFalse(orphan.exists())
        self.assertTrue(layout.game.is_dir())

    def test_promote_dll_and_discard_preserves_live_install(self):
        inst = self.tmp / 'inst'
        layout = make_fake_install(inst)
        src_dir = inst / 'prepare' / 'work' / 'active' / 'ID1-RT-O1' / 'update'
        src_dir.mkdir(parents=True)
        src_dll = src_dir / mp4_standalone.DLL_NAME
        src_dll.write_bytes(b'DLL-BYTES')
        Path(str(src_dll) + '.id').write_text('id\n', encoding='ascii')
        Path(str(src_dll) + '.build.json').write_text('{}\n', encoding='utf-8')

        promoted = mp4_standalone.promote_dll(src_dll, layout)
        self.assertEqual(promoted.resolve(), (inst / 'prepare' / 'build' / mp4_standalone.DLL_NAME).resolve())
        self.assertEqual(promoted.read_bytes(), b'DLL-BYTES')

        # Discard staging cleans prepare/work/active and prepare-state.json but keeps prepare/build and saves!
        (inst / 'save').mkdir()
        (inst / 'save' / 'main').write_bytes(b'SAVE')
        mp4_standalone.write_state(layout, 'CANCELLED', mode='rebuild', stage='COMPILING_NATIVE')
        mp4_standalone.discard_staging(layout)
        self.assertFalse((inst / 'prepare' / 'work' / 'active').exists())
        self.assertFalse(mp4_standalone.state_path(layout).exists())
        self.assertTrue(promoted.is_file())
        self.assertEqual((inst / 'save' / 'main').read_bytes(), b'SAVE')

    def test_relocation_safe_config_digest(self):
        inst_a = self.tmp / 'LocationA' / 'MP4ReCOMP'
        make_fake_install(inst_a)
        src_a = inst_a / 'prepare' / 'src'
        cc_a = inst_a / 'tools' / 'llvm' / 'bin' / 'clang.exe'
        cc_a.write_bytes(b'cc')
        flags_a = ['-O1', f'-I{src_a / "runtime"}']
        d_a = mp4_native_opt.config_digest(src_a, flags_a, cc_a, 'clang 21')

        # Move entire installation folder to LocationB with a different name
        inst_b = self.tmp / 'LocationB' / 'Renamed Install'
        inst_b.parent.mkdir(parents=True)
        shutil.move(str(inst_a), str(inst_b))
        src_b = inst_b / 'prepare' / 'src'
        cc_b = inst_b / 'tools' / 'llvm' / 'bin' / 'clang.exe'
        flags_b = ['-O1', f'-I{src_b / "runtime"}']
        d_b = mp4_native_opt.config_digest(src_b, flags_b, cc_b, 'clang 21')
        self.assertEqual(d_a, d_b)


if __name__ == '__main__':
    unittest.main()
