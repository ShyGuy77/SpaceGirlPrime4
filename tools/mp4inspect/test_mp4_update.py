#!/usr/bin/env python3
"""REL-01E: Unit tests for verified local update, compatibility precheck, migration, power-loss recovery, and rollback."""
import hashlib
import io
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import mp4_update as upd

IDENTITY_V1 = '752a55f3b820c47b-8275FBE1EC5191C2'
IDENTITY_V2 = 'aaaaaaaaaaaaaaaa-8275FBE1EC5191C2'
IMPLIB_V1_BYTES = b'fake-implib-v1'
IMPLIB_V2_BYTES = b'fake-implib-v2-abi-changed'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def build_synthetic_package(zip_path, *, app_version='MP4-0.2.10', identity=IDENTITY_V1,
                            implib_bytes=IMPLIB_V1_BYTES, exe_bytes=b'MZ-v1-exe',
                            shader_id='f92176cedb24', dlaa_commit='9981c6350dc58c0ce21f024fd65e31e851c31689',
                            extra_files=None, mutate_after_manifest=None, raw_member_override=None,
                            include_emergency_scripts=True):
    """Build a synthetic schema-v2 release package ZIP matching mp4_make_release.py's exact structure."""
    files = {
        'mp4recomp.exe': exe_bytes,
        'README.txt': f'MP4ReCOMP {app_version}\r\n'.encode(),
        'prepare/src/build/mp4-id1/mp4recomp.dll.a': implib_bytes,
        'prepare/src/tools/mp4inspect/mp4_update.py': (HERE / 'mp4_update.py').read_bytes(),
        'tools/python/python.exe': b'stub-python',
    }
    if include_emergency_scripts:
        repo = HERE.parents[1]
        files['ROLLBACK.cmd'] = (repo / 'tools/release/ROLLBACK.cmd').read_bytes()
        files['tools/emergency-rollback.ps1'] = (repo / 'tools/release/emergency-rollback.ps1').read_bytes()
    if extra_files:
        files.update(extra_files)

    src_map = {k.removeprefix('prepare/src/'): sha(v) for k, v in files.items() if k.startswith('prepare/src/')}
    files['mp4recomp.exe.gamelib-id.json'] = (json.dumps({
        'schema': 1, 'identity': identity, 'exe_sha256': sha(files['mp4recomp.exe'])
    }, indent=1) + '\n').encode()
    files['prepare/manifest.json'] = (json.dumps({
        'kind': 'mp4recomp-prepare-bundle', 'version': 1, 'standalone': 1,
        'program_identity': identity, 'files': src_map,
    }, indent=1) + '\n').encode()
    files['tool-files.json'] = (json.dumps(
        {k: sha(v) for k, v in sorted(files.items()) if k.startswith('tools/')}, indent=1
    ) + '\n').encode()

    manifest = {
        'schema': 2,
        'identity': identity,
        'app_version': app_version,
        'package_format': 2,
        'gamelib_identity': identity,
        'implib_sha256': sha(implib_bytes),
        'shader_translator_id': shader_id,
        'dlaa_sdk_commit': dlaa_commit,
        'install_layout_version': 2,
        'settings_schema': 1,
        'min_migrate_from_layout': 1,
        'trust_model': 'integrity_only_unsigned',
        'trust_note': upd.TRUST_NOTICE,
        'files': [{'path': k, 'bytes': len(v), 'sha256': sha(v), 'license': 'MIT'} for k, v in sorted(files.items())],
    }
    files['release-manifest.json'] = (json.dumps(manifest, indent=1) + '\n').encode()
    files['SHA256SUMS'] = ''.join(f'{sha(v)}  {k}\n' for k, v in sorted(files.items())).encode()

    if mutate_after_manifest:
        mutate_after_manifest(files)

    with zipfile.ZipFile(zip_path, 'w', zipfile.ZIP_DEFLATED) as zf:
        for rel, data in sorted(files.items()):
            zf.writestr(f'MP4ReCOMP-win-x64/{rel}', data)
        if raw_member_override:
            for raw_name, data, ext_attr in raw_member_override:
                zi = zipfile.ZipInfo(raw_name)
                if ext_attr is not None:
                    zi.external_attr = ext_attr
                zf.writestr(zi, data)
    return zip_path


def extract_package(zip_path, dest_dir):
    dest_dir = Path(dest_dir)
    dest_dir.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zip_path, 'r') as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            rel = info.filename.split('/', 1)[1]
            out = dest_dir / rel
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(zf.read(info))


def seed_user_data_and_game(install, *, dll_bytes=b'MZ-gamelib-v1', dll_id=IDENTITY_V1, legacy_layout=False):
    install = Path(install)
    (install / 'save/save_0').mkdir(parents=True, exist_ok=True)
    (install / 'save/save_0/main').write_bytes(b'save-data-v1')
    (install / 'larecomp.ini').write_text('fullscreen=1\nmp4_upscale=2\n', encoding='utf-8')
    (install / 'cache').mkdir(parents=True, exist_ok=True)
    (install / 'cache/vk_pipelines.bin').write_bytes(b'vk-cache-data')
    (install / 'fonts').mkdir(parents=True, exist_ok=True)
    (install / 'fonts/nintendo_ext_003.ttf').write_bytes(b'font-bytes')
    (install / 'mods/my_mod').mkdir(parents=True, exist_ok=True)
    (install / 'mods/my_mod/patch.txt').write_text('mod-ok', encoding='utf-8')
    (install / 'mp4_ngx_bridge.dll').write_bytes(b'user-built-bridge')
    (install / 'nvngx_dlss.dll').write_bytes(b'user-dlss-dll')
    (install / 'LICENSE-NVIDIA-RTX-SDKs.txt').write_text('nvidia-license', encoding='utf-8')
    (install / 'prepare/status').mkdir(parents=True, exist_ok=True)
    (install / 'prepare/status/dlaa-acceptance.json').write_text(
        json.dumps({'accepted': True, 'sdk_commit': '9981c6350dc58c0ce21f024fd65e31e851c31689'}), encoding='utf-8'
    )

    if legacy_layout:
        game = install / 'prepare/work/fresh-20261201/game'
        (game / 'exefs').mkdir(parents=True, exist_ok=True)
        (game / 'exefs/main').write_bytes(b'main-nso')
        (game / 'romfs.bin').write_bytes(b'romfs-stub')
        dll_dir = install / 'prepare/work/fresh-20261201/out'
        dll_dir.mkdir(parents=True, exist_ok=True)
        dll = dll_dir / upd.DLL_NAME
        dll.write_bytes(dll_bytes)
        (dll_dir / (upd.DLL_NAME + '.id')).write_text(dll_id + '\n', encoding='utf-8')
        (dll_dir / (upd.DLL_NAME + '.build.json')).write_text('{"v":1}\n', encoding='utf-8')
        (install / 'mp4-game.txt').write_text(f'{game.resolve()}\n{dll.resolve()}\n', encoding='utf-8')
    else:
        game = install / 'prepare/game'
        (game / 'exefs').mkdir(parents=True, exist_ok=True)
        (game / 'exefs/main').write_bytes(b'main-nso')
        (game / 'romfs.bin').write_bytes(b'romfs-stub')
        bdir = install / 'prepare/build'
        bdir.mkdir(parents=True, exist_ok=True)
        dll = bdir / upd.DLL_NAME
        dll.write_bytes(dll_bytes)
        (bdir / (upd.DLL_NAME + '.id')).write_text(dll_id + '\n', encoding='utf-8')
        (bdir / (upd.DLL_NAME + '.build.json')).write_text('{"v":1}\n', encoding='utf-8')
        (install / 'mp4-game.txt').write_text(f'prepare/game\nprepare/build/{upd.DLL_NAME}\n', encoding='utf-8')


class TestMp4Update(unittest.TestCase):
    def assert_user_data_intact(self, install, expected_save=b'save-data-v1'):
        self.assertEqual((install / 'save/save_0/main').read_bytes(), expected_save)
        self.assertEqual((install / 'larecomp.ini').read_text(encoding='utf-8'), 'fullscreen=1\nmp4_upscale=2\n')
        self.assertEqual((install / 'cache/vk_pipelines.bin').read_bytes(), b'vk-cache-data')
        self.assertEqual((install / 'fonts/nintendo_ext_003.ttf').read_bytes(), b'font-bytes')
        self.assertEqual((install / 'mods/my_mod/patch.txt').read_text(encoding='utf-8'), 'mod-ok')
        self.assertEqual((install / 'mp4_ngx_bridge.dll').read_bytes(), b'user-built-bridge')
        self.assertEqual((install / 'nvngx_dlss.dll').read_bytes(), b'user-dlss-dll')
        self.assertEqual((install / 'LICENSE-NVIDIA-RTX-SDKs.txt').read_text(encoding='utf-8'), 'nvidia-license')
        self.assertEqual((install / 'prepare/game/romfs.bin').read_bytes(), b'romfs-stub')

    def test_bad_packages_rejected_without_touching_install(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            install = td / 'install'
            z1 = build_synthetic_package(td / 'v1.zip')
            extract_package(z1, install)
            seed_user_data_and_game(install)
            orig_exe = (install / 'mp4recomp.exe').read_bytes()

            # 1. Corrupt ZIP
            bad_zip = td / 'corrupt.zip'
            bad_zip.write_bytes(b'not a zip at all')
            with self.assertRaises(upd.UpdateError) as cm:
                upd.inspect_update(install, bad_zip)
            self.assertEqual(cm.exception.category, 'UPDATE_ZIP_CORRUPT')

            # 2. Expected SHA-256 mismatch
            with self.assertRaises(upd.UpdateError) as cm:
                upd.inspect_update(install, z1, expected_sha256='0' * 64)
            self.assertEqual(cm.exception.category, 'UPDATE_SHA256_MISMATCH')

            # 3. Tampered member after manifest
            z_tamper = build_synthetic_package(
                td / 'tampered.zip',
                mutate_after_manifest=lambda f: f.__setitem__('mp4recomp.exe', b'MZ-TAMPERED')
            )
            with self.assertRaises(upd.UpdateError) as cm:
                upd.inspect_update(install, z_tamper)
            self.assertEqual(cm.exception.category, 'UPDATE_MANIFEST_MISMATCH')

            # 4. Zip-slip path traversal
            z_slip = build_synthetic_package(
                td / 'slip.zip',
                raw_member_override=[('../evil.txt', b'x', None)]
            )
            with self.assertRaises(upd.UpdateError) as cm:
                upd.inspect_update(install, z_slip)
            self.assertEqual(cm.exception.category, 'UPDATE_ZIP_UNSAFE_PATH')

            # 5. Symlink member
            z_sym = build_synthetic_package(
                td / 'sym.zip',
                raw_member_override=[('MP4ReCOMP-win-x64/link.txt', b'target', 0o120777 << 16)]
            )
            with self.assertRaises(upd.UpdateError) as cm:
                upd.inspect_update(install, z_sym)
            self.assertEqual(cm.exception.category, 'UPDATE_ZIP_UNSAFE_PATH')

            # 6. Forbidden NVIDIA / user-data / decrypt file inside ZIP
            for bad_name in ('nvngx_dlss.dll', 'save/evil', 'prod.keys', 'tools/zaimport.exe'):
                z_forb = build_synthetic_package(td / f'forb_{bad_name.replace("/", "_")}.zip', extra_files={bad_name: b'x'})
                with self.assertRaises(upd.UpdateError) as cm:
                    upd.inspect_update(install, z_forb)
                self.assertEqual(cm.exception.category, 'UPDATE_PACKAGE_FORBIDDEN_FILE')

            self.assertEqual((install / 'mp4recomp.exe').read_bytes(), orig_exe)
            self.assert_user_data_intact(install)

    def test_compatible_update_and_rollback_preserves_newer_saves(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            install = td / 'install'
            z1 = build_synthetic_package(td / 'v1.zip', app_version='MP4-0.2.10', exe_bytes=b'MZ-v1', extra_files={'old_only.txt': b'old'})
            z2 = build_synthetic_package(td / 'v2.zip', app_version='MP4-0.2.11-local', exe_bytes=b'MZ-v2', extra_files={'new_only.txt': b'new'})
            extract_package(z1, install)
            seed_user_data_and_game(install)

            rep = upd.inspect_update(install, z2)
            self.assertTrue(rep['ok'])
            self.assertTrue(rep['integrity_verified'])
            self.assertFalse(rep['publisher_authenticated'])
            self.assertEqual(rep['trust_model'], 'integrity_only_unsigned')
            self.assertEqual(rep['dll_compatibility'], 'REUSE_DLL')

            state = upd.apply_update(install, z2)
            self.assertEqual(state['status'], 'OK')
            self.assertEqual((install / 'mp4recomp.exe').read_bytes(), b'MZ-v2')
            self.assertTrue((install / 'new_only.txt').is_file())
            self.assertFalse((install / 'old_only.txt').exists())
            self.assertFalse((install / 'prepare/status/post-update-rebuild.json').exists())
            self.assert_user_data_intact(install)

            # Player plays on v2 and creates a newer save
            (install / 'save/save_0/main').write_bytes(b'save-data-v2-newer')

            # Rollback to v1 must restore v1 runtime, delete new_only.txt, restore old_only.txt, AND keep newer v2 save!
            rb = upd.rollback_update(install)
            self.assertEqual(rb['status'], 'OK')
            self.assertEqual((install / 'mp4recomp.exe').read_bytes(), b'MZ-v1')
            self.assertTrue((install / 'old_only.txt').is_file())
            self.assertFalse((install / 'new_only.txt').exists())
            self.assert_user_data_intact(install, expected_save=b'save-data-v2-newer')

    def test_abi_change_flags_rebuild_and_rollback_restores_compatible_dll_pairing(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            install = td / 'install'
            z1 = build_synthetic_package(td / 'v1.zip', app_version='MP4-0.2.10', identity=IDENTITY_V1, implib_bytes=IMPLIB_V1_BYTES, exe_bytes=b'MZ-v1')
            z2 = build_synthetic_package(td / 'v2-abi.zip', app_version='MP4-0.3.0-abi', identity=IDENTITY_V2, implib_bytes=IMPLIB_V2_BYTES, exe_bytes=b'MZ-v2-abi')
            extract_package(z1, install)
            seed_user_data_and_game(install, dll_bytes=b'MZ-gamelib-v1', dll_id=IDENTITY_V1)

            rep = upd.inspect_update(install, z2)
            self.assertEqual(rep['dll_compatibility'], 'REBUILD_REQUIRED')

            upd.apply_update(install, z2)
            self.assertTrue((install / 'prepare/status/post-update-rebuild.json').is_file())

            # Simulate user rebuilding a new v2 game DLL under v2
            (install / 'prepare/build' / upd.DLL_NAME).write_bytes(b'MZ-gamelib-v2-rebuilt')
            (install / 'prepare/build' / (upd.DLL_NAME + '.id')).write_text(IDENTITY_V2 + '\n', encoding='utf-8')

            # Roll back v2 -> v1: MUST restore BOTH v1 runtime AND v1 compatible game DLL pairing!
            upd.rollback_update(install)
            self.assertEqual((install / 'mp4recomp.exe').read_bytes(), b'MZ-v1')
            self.assertEqual((install / 'prepare/build' / upd.DLL_NAME).read_bytes(), b'MZ-gamelib-v1')
            self.assertEqual((install / 'prepare/build' / (upd.DLL_NAME + '.id')).read_text(encoding='utf-8').strip(), IDENTITY_V1)
            self.assertFalse((install / 'prepare/status/post-update-rebuild.json').exists())
            self.assert_user_data_intact(install)

    def test_mid_commit_failure_auto_rolls_back(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            install = td / 'install'
            z1 = build_synthetic_package(td / 'v1.zip', app_version='MP4-0.2.10', exe_bytes=b'MZ-v1')
            z2 = build_synthetic_package(td / 'v2.zip', app_version='MP4-0.2.11', exe_bytes=b'MZ-v2')
            extract_package(z1, install)
            seed_user_data_and_game(install)

            with self.assertRaises(upd.UpdateError) as cm:
                upd.apply_update(install, z2, simulate_fail_after=3)
            self.assertEqual(cm.exception.category, 'SIMULATED_MID_COMMIT_FAILURE')
            self.assertEqual((install / 'mp4recomp.exe').read_bytes(), b'MZ-v1')
            state = json.loads((install / 'prepare/status/update-state.json').read_text(encoding='utf-8'))
            self.assertEqual(state['action'], 'auto_rollback')
            self.assert_user_data_intact(install)

    def test_power_loss_mid_commit_emergency_rollback_cmd_without_exe_or_python(self):
        """Simulate power loss mid-COMMITTING that wipes mp4recomp.exe AND tools/python/, then recover via ROLLBACK.cmd."""
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            install = td / 'install'
            z1 = build_synthetic_package(td / 'v1.zip', app_version='MP4-0.2.10', exe_bytes=b'MZ-v1-good')
            z2 = build_synthetic_package(td / 'v2.zip', app_version='MP4-0.2.11', exe_bytes=b'MZ-v2-new', extra_files={'v2_extra.txt': b'extra'})
            extract_package(z1, install)
            seed_user_data_and_game(install, dll_bytes=b'MZ-gamelib-v1-good', dll_id=IDENTITY_V1)

            # Apply v2 so rollback snapshot of v1 is created, then simulate a power loss mid-COMMITTING that bricks exe + python + dll
            upd.apply_update(install, z2)
            (install / 'mp4recomp.exe').write_bytes(b'CORRUPT-HALF-WRITTEN')
            (install / 'tools/python/python.exe').unlink()
            (install / 'prepare/build' / upd.DLL_NAME).write_bytes(b'CORRUPT-DLL')
            upd._write_journal(install, 'COMMITTING', from_version='MP4-0.2.10', target_version='MP4-0.2.11', rollback_ready=True)

            # Run standalone ROLLBACK.cmd --quiet (ZERO Python, ZERO mp4recomp.exe dependency!)
            res = subprocess.run(
                ['cmd.exe', '/c', str(install / 'ROLLBACK.cmd'), '--quiet'],
                cwd=str(install), capture_output=True, text=True, timeout=60
            )
            self.assertEqual(res.returncode, 0, f'ROLLBACK.cmd failed: {res.stdout}\n{res.stderr}')
            self.assertEqual((install / 'mp4recomp.exe').read_bytes(), b'MZ-v1-good')
            self.assertEqual((install / 'tools/python/python.exe').read_bytes(), b'stub-python')
            self.assertEqual((install / 'prepare/build' / upd.DLL_NAME).read_bytes(), b'MZ-gamelib-v1-good')
            self.assertFalse((install / 'v2_extra.txt').exists())
            journal = json.loads((install / 'prepare/status/update-journal.json').read_text(encoding='utf-8'))
            self.assertEqual(journal['phase'], 'RECOVERED_BY_EMERGENCY_ROLLBACK')
            self.assert_user_data_intact(install)

    def test_legacy_rel01c_layout_v1_migration(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            install = td / 'install'
            z1 = build_synthetic_package(td / 'v1.zip', app_version='MP4-0.2.10', exe_bytes=b'MZ-v1')
            z2 = build_synthetic_package(td / 'v2.zip', app_version='MP4-0.2.11', exe_bytes=b'MZ-v2')
            extract_package(z1, install)
            seed_user_data_and_game(install, legacy_layout=True)

            rep = upd.inspect_update(install, z2)
            self.assertTrue(rep['migration_needed'])
            self.assertEqual(rep['current_layout_version'], 1)
            self.assertEqual(rep['dll_compatibility'], 'REUSE_DLL')

            upd.apply_update(install, z2)
            self.assertTrue((install / 'prepare/game/romfs.bin').is_file())
            self.assertTrue((install / 'prepare/build' / upd.DLL_NAME).is_file())
            self.assertEqual(
                (install / 'mp4-game.txt').read_text(encoding='utf-8'),
                f'prepare/game\nprepare/build/{upd.DLL_NAME}\n'
            )
            self.assertTrue((install / 'prepare/status/larecomp.ini.pre-update.bak').is_file())
            self.assert_user_data_intact(install)


if __name__ == '__main__':
    unittest.main()
