#!/usr/bin/env python3
"""REL-01E-Import: .xci / .nsp input (both encrypted with user-supplied prod.keys and already-decrypted).
Every file and key here is artificial (test vectors only): no Nintendo game data, no real Switch keys."""
import hashlib
import io
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mp4_container as c
import mp4_standalone as s
from mp4_launcher_pipeline import PipelineError

BASE_IMAGE = struct.pack('<Q', 0x50) + bytes(range(256)) * 40
PATCH = b'new data from the update'.ljust(0x400, b'.')
MODULES = {name: name.encode() * 50 for name in s.MODULES}

# Synthetic test keys (purely artificial, zero real Switch keys)
TEST_HEADER_KEY = bytes.fromhex('11' * 16 + '22' * 16)
TEST_MASTER_KEY_12 = bytes.fromhex('33' * 16)
TEST_TITLEKEK_SRC = bytes.fromhex('44' * 16)
TEST_KEK_GEN_SRC = bytes.fromhex('55' * 16)
TEST_KEY_GEN_SRC = bytes.fromhex('66' * 16)
TEST_KAK_APP_SRC = bytes.fromhex('77' * 16)
TEST_RIGHTS_ID = bytes.fromhex('010019a01e2f28000000000000000013')
TEST_BASE_SEC_KEY = bytes.fromhex('aa' * 16)
TEST_UPD_SEC_KEY = bytes.fromhex('bb' * 16)


def test_keyset_text(*, include_derived=True, include_master=True, header_key=TEST_HEADER_KEY):
    aes = c.get_aes()
    lines = []
    if header_key is not None:
        lines.append(f'header_key = {header_key.hex()}')
    if include_master:
        lines.append(f'master_key_12 = {TEST_MASTER_KEY_12.hex()}')
        lines.append(f'titlekek_source = {TEST_TITLEKEK_SRC.hex()}')
        lines.append(f'aes_kek_generation_source = {TEST_KEK_GEN_SRC.hex()}')
        lines.append(f'aes_key_generation_source = {TEST_KEY_GEN_SRC.hex()}')
        lines.append(f'key_area_key_application_source = {TEST_KAK_APP_SRC.hex()}')
    if include_derived:
        tkek = aes.ecb_decrypt(TEST_MASTER_KEY_12, TEST_TITLEKEK_SRC)
        t = aes.ecb_decrypt(TEST_MASTER_KEY_12, TEST_KEK_GEN_SRC)
        t = aes.ecb_decrypt(t, TEST_KAK_APP_SRC)
        kak = aes.ecb_decrypt(t, TEST_KEY_GEN_SRC)
        lines.append(f'titlekek_12 = {tkek.hex()}')
        lines.append(f'key_area_key_application_12 = {kak.hex()}')
    return '\n'.join(lines) + '\n'


def make_ticket(rights_id, dec_title_key, *, title_key_type=0, sig_type=0x10004):
    aes = c.get_aes()
    tkek = aes.ecb_decrypt(TEST_MASTER_KEY_12, TEST_TITLEKEK_SRC)
    enc_tk = aes.ecb_encrypt(tkek, dec_title_key)
    skip = c._TIK_SIG_SKIP[sig_type]
    hdr = struct.pack('<I', sig_type).ljust(skip, b'\0')
    body = bytearray(0x180)
    body[0x40:0x50] = enc_tk
    body[0x141] = title_key_type
    body[0x160:0x170] = rights_id
    return hdr + bytes(body)


def pfs(files, magic=b'PFS0'):
    names, table, data, width = b'', b'', b'', 0x18 if magic == b'PFS0' else 0x40
    for name, content in files.items():
        table += struct.pack('<QQI', len(data), len(content), len(names)).ljust(width, b'\0')
        names += name.encode() + b'\0'
        data += content
    return magic + struct.pack('<III', len(files), len(names), 0) + table + names + data


def nca(sections, title=c.TITLE, kind=0, *, encrypt_key=None, rights_id=None, key_gen=0x13, header_key=TEST_HEADER_KEY):
    """sections: [(data, fs header)] or [(data, fs header, custom_encrypt_fn)]"""
    head, body = bytearray(0xC00), b''
    head[0x200:0x204], head[0x205] = b'NCA3', kind
    head[0x220] = key_gen
    struct.pack_into('<Q', head, 0x210, title)

    aes = c.get_aes() if encrypt_key is not None else None
    if encrypt_key is not None:
        if rights_id is not None:
            head[0x230:0x240] = rights_id
        else:
            t = aes.ecb_decrypt(TEST_MASTER_KEY_12, TEST_KEK_GEN_SRC)
            t = aes.ecb_decrypt(t, TEST_KAK_APP_SRC)
            kak = aes.ecb_decrypt(t, TEST_KEY_GEN_SRC)
            head[0x320:0x330] = aes.ecb_encrypt(kak, encrypt_key)

    for i, item in enumerate(sections):
        data, fs = item[0], item[1]
        enc_fn = item[2] if len(item) > 2 else None
        data = data.ljust(-(-len(data) // 0x200) * 0x200, b'\0')
        at = 0xC00 + len(body)
        struct.pack_into('<II', head, 0x240 + i * 16, at // 0x200, (at + len(data)) // 0x200)
        head[0x400 + i * 0x200:0x600 + i * 0x200] = fs
        head[0x280 + i * 32:0x2A0 + i * 32] = hashlib.sha256(fs).digest()
        if encrypt_key is not None and fs[4] != 1:
            if enc_fn is not None:
                data = enc_fn(data, at, fs, encrypt_key)
            else:
                hi = struct.unpack_from('<Q', fs, 0x140)[0]
                data = aes.ctr_crypt(encrypt_key, hi, at >> 4, data)
        body += data

    hdr_bytes = aes.xts_crypt(header_key, bytes(head), 0, encrypt=True) if encrypt_key is not None else bytes(head)
    return hdr_bytes + body


def exefs(modules, ctr_hi=0x0000000100000000):
    files = pfs(modules)
    table = hashlib.sha256(files).digest()
    fs = bytearray(0x200)
    fs[2:5] = bytes((1, 2, 3))          # PFS0 + SHA256 + AES-CTR
    fs[8:0x28] = hashlib.sha256(table).digest()
    struct.pack_into('<IIQQQQ', fs, 0x28, 0x10000, 2, 0, len(table), 0x200, len(files))
    struct.pack_into('<Q', fs, 0x140, ctr_hi)
    return table.ljust(0x200, b'\0') + files, bytes(fs)


def romfs_header(at, size, kind=3, ctr_hi=0x0000000200000000):
    fs = bytearray(0x200)
    fs[2:5] = bytes((0, 3, kind))
    fs[8:12] = b'IVFC'
    struct.pack_into('<I', fs, 0x14, 7)
    struct.pack_into('<QQ', fs, 0x18 + 5 * 0x18, at, size)
    struct.pack_into('<Q', fs, 0x140, ctr_hi)
    return fs


def base_nca(**more):
    return nca([exefs({'main': b'old'}), (b'H' * 0x200 + BASE_IMAGE, bytes(romfs_header(0x200, len(BASE_IMAGE))))], **more)


def update_nca(modules=MODULES, change=lambda table: table, sparse=0, *, encrypted=False,
               rights_id=None, multi_bucket=False, header_key=TEST_HEADER_KEY):
    """The result: 0x200 of hashes, 0x1000 of the base, 0x400 of the update, the base from 0x1400 on."""
    size = len(BASE_IMAGE)
    pieces = [(0, 0, 1), (0x200, 0x200, 0), (0x1200, 0x200, 1), (0x1600, 0x1600, 0)]
    if multi_bucket:
        p0 = struct.pack('<IIQ', 0, 2, 0x1200) + b''.join(struct.pack('<QQI', *p) for p in pieces[:2])
        p1 = struct.pack('<IIQ', 0, 2, 0x200 + size) + b''.join(struct.pack('<QQI', *p) for p in pieces[2:])
        table = (struct.pack('<IIQ', 0, 2, 0x200 + size).ljust(c.NODE, b'\0')
                 + p0.ljust(c.NODE, b'\0') + p1.ljust(c.NODE, b'\0'))
    else:
        page = struct.pack('<IIQ', 0, len(pieces), 0x200 + size) + b''.join(struct.pack('<QQI', *p) for p in pieces)
        table = struct.pack('<IIQ', 0, 1, 0x200 + size).ljust(c.NODE, b'\0') + page.ljust(c.NODE, b'\0')

    data = b'h' * 0x200 + PATCH.ljust(0x600, b'\0')
    fs = romfs_header(0x200, size, 4, ctr_hi=0x0000000300000001)
    ind_off = len(data)
    table = change(table)
    struct.pack_into('<QQ4sII', fs, 0x100, ind_off, len(table), b'BKTR', 1, len(pieces))

    # Build AES-CTR-Ex table with two generations (gen=2 for 0..0x300, gen=5 for 0x300..ind_off)
    xents = [(0, 0, 2), (0x300, 0, 5)]
    xpage = struct.pack('<IIQ', 0, len(xents), ind_off) + b''.join(struct.pack('<QII', *x) for x in xents)
    xtable = struct.pack('<IIQ', 0, 1, ind_off).ljust(c.NODE, b'\0') + xpage.ljust(c.NODE, b'\0')
    ctrex_off = ind_off + len(table)
    struct.pack_into('<QQ4sII', fs, 0x120, ctrex_off, len(xtable), b'BKTR', 1, len(xents))
    struct.pack_into('<H', fs, 0x170, sparse)

    if not encrypted:
        return nca([exefs(modules), (data + table + xtable, bytes(fs))])

    def enc_bktr_section(sec_bytes, sec_start_in_nca, fs_hdr, key16):
        aes = c.get_aes()
        hi_plain = struct.unpack_from('<Q', fs_hdr, 0x140)[0]
        hi_upper = hi_plain & 0xFFFFFFFF00000000
        out = bytearray(sec_bytes)
        # Encrypt storage-1 data using CTR-Ex subsection generations
        for (s0, _, gen), nxt in zip(xents, xents[1:] + [(ind_off, 0, 0)]):
            seg_end = nxt[0]
            out[s0:seg_end] = aes.ctr_crypt(key16, hi_upper | gen, (sec_start_in_nca + s0) >> 4, bytes(out[s0:seg_end]))
        # Encrypt BKTR indirect + CTR-Ex tables + padding with section plain hi
        out[ind_off:] = aes.ctr_crypt(key16, hi_plain, (sec_start_in_nca + ind_off) >> 4, bytes(out[ind_off:]))
        return bytes(out)

    return nca(
        [exefs(modules), (data + table + xtable, bytes(fs), enc_bktr_section)],
        encrypt_key=TEST_UPD_SEC_KEY, rights_id=rights_id, header_key=header_key,
    )


WANTED = BASE_IMAGE[:0x1000] + PATCH + BASE_IMAGE[0x1400:]


def xci(files, key_area=0):
    root = pfs({'update': pfs({}, b'HFS0'), 'secure': pfs(files, b'HFS0')}, b'HFS0')
    head = bytearray(0x200)
    head[0x100:0x104] = b'HEAD'
    struct.pack_into('<Q', head, 0x130, 0x200)
    return b'\0' * key_area + bytes(head) + root


def noise(n):
    return b''.join(hashlib.sha256(struct.pack('<I', i)).digest() for i in range(n // 32))


GAME, PATCHED = {'a.nca': base_nca(), 'a.cnmt.nca': nca([], kind=1)}, {'b.nca': update_nca(), 'b.tik': b'ticket'}


class Reading(unittest.TestCase):
    def open(self, *packages, keys=None):
        return c.open_game([io.BytesIO(p) for p in packages], keys=keys)

    def stops(self, category, *packages, keys=None):
        with self.assertRaises(PipelineError) as e:
            self.open(*packages, keys=keys)
        self.assertEqual(str(e.exception), category)

    def test_readable_pair(self):
        for base in (xci(GAME), xci(GAME, 0x1000), pfs(GAME)):
            for order in ((base, pfs(PATCHED)), (pfs(PATCHED), base)):
                game = self.open(*order)
                self.assertEqual({n: p.read(0, p.size) for n, p in game.exefs.items()}, MODULES)
                self.assertEqual(game.size, len(WANTED))
                self.assertEqual(b''.join(game.blocks()), WANTED)

    def test_encrypted_pair_key_area_and_common_ticket_and_multi_bucket(self):
        enc_base = base_nca(encrypt_key=TEST_BASE_SEC_KEY)
        enc_upd = update_nca(encrypted=True, rights_id=TEST_RIGHTS_ID, multi_bucket=True)
        tik = make_ticket(TEST_RIGHTS_ID, TEST_UPD_SEC_KEY, title_key_type=0)
        enc_game = {'a.nca': enc_base, 'a.cnmt.nca': nca([], kind=1, encrypt_key=TEST_BASE_SEC_KEY)}
        enc_patch = {'b.nca': enc_upd, 'b.tik': tik}

        with tempfile.TemporaryDirectory() as td:
            pk = Path(td) / 'prod.keys'
            # 1. With derived keys listed directly
            pk.write_text(test_keyset_text(include_derived=True, include_master=False), encoding='utf-8')
            ks1 = c.KeySet.from_files(pk)
            for base_pkg in (xci(enc_game), xci(enc_game, 0x1000), pfs(enc_game)):
                game = self.open(base_pkg, pfs(enc_patch), keys=ks1)
                self.assertEqual({n: p.read(0, p.size) for n, p in game.exefs.items()}, MODULES)
                self.assertEqual(game.size, len(WANTED))
                self.assertEqual(b''.join(game.blocks()), WANTED)

            # 2. Deriving titlekek_12 and key_area_key_application_12 strictly from master_key_12 + *_source
            pk.write_text(test_keyset_text(include_derived=False, include_master=True), encoding='utf-8')
            ks2 = c.KeySet.from_files(pk)
            with mock.patch.object(c, 'CHUNK', 13):  # unaligned chunk boundaries across CTR-Ex + multi-bucket!
                game = self.open(xci(enc_game), pfs(enc_patch), keys=ks2)
                self.assertEqual(b''.join(game.blocks()), WANTED)

    def test_personalized_ticket_and_title_keys_fallback(self):
        enc_base = base_nca(encrypt_key=TEST_BASE_SEC_KEY)
        enc_upd = update_nca(encrypted=True, rights_id=TEST_RIGHTS_ID)
        pers_tik = make_ticket(TEST_RIGHTS_ID, TEST_UPD_SEC_KEY, title_key_type=1)
        with tempfile.TemporaryDirectory() as td:
            pk = Path(td) / 'prod.keys'
            tk = Path(td) / 'title.keys'
            pk.write_text(test_keyset_text(), encoding='utf-8')
            ks_no_tk = c.KeySet.from_files(pk)
            # Personalized ticket without title.keys -> PERSONALIZED_TICKET
            self.stops('PERSONALIZED_TICKET', xci({'a.nca': enc_base}), pfs({'b.nca': enc_upd, 'b.tik': pers_tik}), keys=ks_no_tk)
            # No ticket and no title.keys -> TITLE_KEY_MISSING
            self.stops('TITLE_KEY_MISSING', xci({'a.nca': enc_base}), pfs({'b.nca': enc_upd}), keys=ks_no_tk)
            # With decrypted key in title.keys -> succeeds!
            tk.write_text(f'{TEST_RIGHTS_ID.hex()} = {TEST_UPD_SEC_KEY.hex()}\n', encoding='utf-8')
            ks_with_tk = c.KeySet.from_files(pk, tk)
            game = self.open(xci({'a.nca': enc_base}), pfs({'b.nca': enc_upd, 'b.tik': pers_tik}), keys=ks_with_tk)
            self.assertEqual(b''.join(game.blocks()), WANTED)

    def test_bad_and_outdated_keys(self):
        enc_base = base_nca(encrypt_key=TEST_BASE_SEC_KEY)
        enc_upd = update_nca(encrypted=True, rights_id=TEST_RIGHTS_ID)
        tik = make_ticket(TEST_RIGHTS_ID, TEST_UPD_SEC_KEY)
        with tempfile.TemporaryDirectory() as td:
            pk = Path(td) / 'prod.keys'
            # Missing header_key -> KEYS_INVALID
            pk.write_text('master_key_00 = ' + '00' * 16 + '\n', encoding='utf-8')
            with self.assertRaises(PipelineError) as cm:
                c.KeySet.from_files(pk)
            self.assertEqual(str(cm.exception), 'KEYS_INVALID')

            # Wrong header_key -> KEYS_INVALID
            pk.write_text(test_keyset_text(header_key=bytes(32)), encoding='utf-8')
            self.stops('KEYS_INVALID', xci({'a.nca': enc_base}), pfs({'b.nca': enc_upd, 'b.tik': tik}), keys=c.KeySet.from_files(pk))

            # Outdated keys (header_key ok, missing key_gen 0x13 keys) -> KEYS_OUTDATED
            pk.write_text(f'header_key = {TEST_HEADER_KEY.hex()}\n', encoding='utf-8')
            self.stops('KEYS_OUTDATED', xci({'a.nca': enc_base}), pfs({'b.nca': enc_upd, 'b.tik': tik}), keys=c.KeySet.from_files(pk))

    def test_small_blocks(self):
        with mock.patch.object(c, 'CHUNK', 7):
            self.assertEqual(b''.join(self.open(xci(GAME), pfs(PATCHED)).blocks()), WANTED)

    def test_encrypted(self):
        hidden = {'a.nca': noise(0x2000)}
        self.stops('INPUT_ENCRYPTED', xci(hidden), pfs(hidden))
        self.stops('INPUT_ENCRYPTED', xci(GAME), pfs(hidden))
        self.stops('INPUT_ENCRYPTED', xci(hidden), pfs(PATCHED))
        self.stops('INPUT_ENCRYPTED', xci(hidden))

    def test_half_decrypted(self):
        b = GAME['a.nca']               # the header is plain, the contents aren't
        at = b.index(b'H' * 0x200) + 0x200
        self.stops('INPUT_ENCRYPTED', xci({'a.nca': b[:at] + noise(0x400) + b[at + 0x400:]}), pfs(PATCHED))
        self.stops('INPUT_ENCRYPTED', xci(GAME), pfs({'b.nca': update_nca(change=lambda t: noise(len(t)))}))
        u = PATCHED['b.nca']
        self.stops('INPUT_ENCRYPTED', xci(GAME), pfs({'b.nca': u[:0xC00] + noise(0x200) + u[0xE00:]}))
        self.stops('INPUT_ENCRYPTED', xci(GAME), pfs({'b.nca': u[:0x410] + b'\xff' + u[0x411:]}))

    def test_missing_or_too_many(self):
        self.stops('MISSING_UPDATE', xci(GAME))
        self.stops('MISSING_BASE_GAME', pfs(PATCHED))
        self.stops('NEED_ONE_GAME_ONE_UPDATE', xci(GAME), pfs(PATCHED), pfs(PATCHED))
        self.stops('NEED_ONE_GAME_ONE_UPDATE', xci(GAME), xci(GAME), pfs(PATCHED))

    def test_other_game(self):
        self.stops('WRONG_GAME', xci({'a.nca': base_nca(title=0x0100000000010000)}))

    def test_compressed_inside(self):
        self.stops('COMPRESSED_PACKAGES', xci(GAME), pfs({'b.ncz': b'x'}))

    def test_other_layout(self):
        self.stops('PACKAGE_LAYOUT_UNSUPPORTED', xci(GAME), pfs({'b.nca': update_nca(sparse=1)}))

    def test_damaged(self):
        self.stops('PACKAGE_DAMAGED', b'nothing' * 100)
        self.stops('PACKAGE_DAMAGED', b'')
        self.stops('PACKAGE_DAMAGED', xci(GAME)[:-0x900], pfs(PATCHED))
        for p in (pfs(PATCHED), xci(GAME)):
            for cut in range(0, len(p), 997):   # any cut stops with a category, never a crash
                with self.assertRaises(PipelineError):
                    self.open(p[:cut], xci(GAME) if p[:4] == b'PFS0' else pfs(PATCHED))


class Prepare(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.folder, install = self.root / 'my game', self.root / 'install'
        self.folder.mkdir(), install.mkdir()
        self.layout = mock.Mock(install=install, work=install / 'work', game=install / 'prepare' / 'game', stage_dir=install / 'prepare' / 'status')
        self.said = []
        for name, value in (('MODULES', {n: hashlib.sha256(d).hexdigest() for n, d in MODULES.items()}),
                            ('IMAGE_SIZE', len(WANTED)), ('IMAGE_HASH', hashlib.sha256(WANTED).hexdigest())):
            p = mock.patch.object(s, name, value)
            p.start(), self.addCleanup(p.stop)
        p = mock.patch.object(s.shutil, 'disk_usage', lambda path: mock.Mock(free=1 << 40))
        p.start(), self.addCleanup(p.stop)

    def put(self, **files):
        for name, data in files.items():
            (self.folder / name.replace('_', '.')).write_bytes(data)

    def stage(self):
        return s.stage(self.layout, self.folder, lambda *a, **k: self.said.append((a, k)))

    def stops(self, category):
        with self.assertRaises(PipelineError) as e:
            self.stage()
        self.assertEqual(str(e.exception), category)

    def check(self, result):
        private, game = result
        self.assertEqual({p.name: p.read_bytes() for p in (game / 'exefs').iterdir()}, MODULES)
        self.assertEqual({p.name: p.read_bytes() for p in (private / 'update').iterdir()}, MODULES)
        self.assertEqual((game / 'romfs.bin').read_bytes(), WANTED)

    def test_readable_files(self):
        self.put(game_xci=xci(GAME), update_nsp=pfs(PATCHED))
        self.check(self.stage())

    def test_encrypted_user_keys_end_to_end_and_zero_key_leakage(self):
        enc_base = base_nca(encrypt_key=TEST_BASE_SEC_KEY)
        enc_upd = update_nca(encrypted=True, rights_id=TEST_RIGHTS_ID, multi_bucket=True)
        tik = make_ticket(TEST_RIGHTS_ID, TEST_UPD_SEC_KEY)
        self.put(game_xci=xci({'a.nca': enc_base}), update_nsp=pfs({'b.nca': enc_upd, 'b.tik': tik}))
        # Missing prod.keys -> PROD_KEYS_NOT_FOUND before writing anything to work/
        self.stops('PROD_KEYS_NOT_FOUND')
        self.assertFalse(self.layout.work.exists())

        # Add user-supplied prod.keys -> stages cleanly, verifies hashes, and never copies or logs keys!
        keys_txt = test_keyset_text()
        (self.folder / 'prod.keys').write_text(keys_txt, encoding='utf-8')
        self.check(self.stage())
        for p in self.layout.install.rglob('*'):
            if p.is_file():
                raw = p.read_bytes()
                self.assertNotIn(TEST_HEADER_KEY.hex().encode(), raw, p)
                self.assertNotIn(TEST_MASTER_KEY_12.hex().encode(), raw, p)
                self.assertNotIn('keys', p.name.lower(), p)

    def test_extracted_folder(self):
        (self.folder / 'exefs').mkdir()
        for name, data in MODULES.items():
            (self.folder / 'exefs' / name).write_bytes(data)
        self.put(romfs_bin=WANTED, game_xci=noise(0x4000))      # (the extracted files win)
        self.check(self.stage())
        self.put(romfs_bin=WANTED[:-1] + b'!')
        self.stops('INPUT_MISMATCH')

    def test_stops(self):
        self.stops('NEED_UPDATED_FOLDER')
        self.put(game_xcz=b'x', update_nsz=b'x')
        self.stops('COMPRESSED_PACKAGES')
        self.put(game_xci=xci(GAME))
        self.stops('MISSING_UPDATE')
        self.put(update_nsp=pfs({'b.nca': update_nca({**MODULES, 'main': b'1.0.0'})}))
        self.stops('WRONG_GAME_VERSION')
        self.assertFalse(self.layout.work.exists())             # (nothing was written before the checks)


class Texts(unittest.TestCase):
    def test_every_category_is_known(self):
        root = Path(__file__).resolve().parents[2]
        launcher = (root / 'runtime/ui/launcher.mm').read_text('utf-8')
        diag = (root / 'runtime/ui/diag_events.h').read_text('utf-8')
        for category in ('INPUT_ENCRYPTED PROD_KEYS_NOT_FOUND KEYS_INVALID KEYS_OUTDATED TITLE_KEY_MISSING '
                         'PERSONALIZED_TICKET COMPRESSED_PACKAGES MISSING_UPDATE MISSING_BASE_GAME '
                         'NEED_ONE_GAME_ONE_UPDATE WRONG_GAME WRONG_GAME_VERSION PACKAGE_DAMAGED '
                         'PACKAGE_LAYOUT_UNSUPPORTED NEED_UPDATED_FOLDER INPUT_MISMATCH LOW_SPACE TOOLS_DAMAGED').split():
            self.assertIn(f'c == "{category}"', launcher)
            self.assertRegex(diag, rf'[|"]{category}[|"]')


if __name__ == '__main__':
    unittest.main()
