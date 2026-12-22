"""REL-01E-Import: Clean-room MIT Switch 1 container reader (.xci / .nsp, NCA3, ExeFS, RomFS, BKTR).

Zero embedded Nintendo keys, key seeds, RSA tables, or third-party decryption libraries. Supports:
  1. Encrypted .xci / .nsp packages using ONLY the player's own prod.keys (and optional title.keys) via OpenSSL
     AES-128-ECB/CTR from the bundled Python runtime's libcrypto-3.dll (keys are read in memory only; never copied
     or logged).
  2. Already-decrypted .xci / .nsp packages with plaintext NCA3 headers and section data (no keys required).

From one base game and one 1.1.0 update: extracts the update's ExeFS modules and streams the patched RomFS image
(base RomFS + update BKTR indirect & AES-CTR-Ex ranges). mp4_standalone.py then verifies all five ExeFS modules
and the 28,167,095,296-byte romfs.bin against the pinned Switch 1 v1.1.0 SHA-256 hashes.
"""
from bisect import bisect_right
import ctypes
import hashlib
from pathlib import Path
import struct
import sys

from mp4_launcher_pipeline import PipelineError

TITLE = 0x010019A01E2F2000          # Metroid Prime 4: Beyond Switch 1 base title ID
FAMILY = ~0x1FFF & ((1 << 64) - 1)  # base (+0x000), update (+0x800), add-ons
PACKAGES, COMPRESSED = ('.xci', '.nsp'), ('.xcz', '.nsz')
CHUNK = 8 << 20
NODE = 0x4000                       # BKTR bucket tree page size
PIECES = (NODE - 0x10) // 0x14      # Indirect entries per page (0x14 bytes each)
CTREX_PIECES = (NODE - 0x10) // 0x10  # AES-CTR-Ex entries per page (0x10 bytes each)
TABLE_LIMIT = 256 << 20
_MASK128 = (1 << 128) - 1
_KEY_AREA_KINDS = {0: 'application', 1: 'ocean', 2: 'system'}
_TIK_SIG_SKIP = {
    0x10000: 0x240, 0x10003: 0x240,  # RSA-4096
    0x10001: 0x140, 0x10004: 0x140,  # RSA-2048
    0x10002: 0x080, 0x10005: 0x080,  # ECDSA
}


def fail(category):
    raise PipelineError(category)


# ------------------------------------------------------------------ OpenSSL libcrypto AES-128 backend
_AES_BACKEND = None


class AesBackend:
    """Fast hardware-accelerated AES-128-ECB and AES-128-CTR via bundled Python's libcrypto-3.dll."""

    def __init__(self, dll_path=None):
        lib = self._load_libcrypto(dll_path)
        self._lib = lib
        c_void_p, c_char_p, c_int = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int
        p_int = ctypes.POINTER(c_int)

        lib.EVP_CIPHER_CTX_new.restype = c_void_p
        lib.EVP_CIPHER_CTX_free.argtypes = [c_void_p]
        lib.EVP_CIPHER_CTX_set_padding.argtypes = [c_void_p, c_int]
        lib.EVP_CIPHER_CTX_set_padding.restype = c_int
        lib.EVP_aes_128_ecb.restype = c_void_p
        lib.EVP_aes_128_ctr.restype = c_void_p
        for fn in (lib.EVP_EncryptInit_ex, lib.EVP_DecryptInit_ex):
            fn.argtypes = [c_void_p, c_void_p, c_void_p, c_char_p, c_char_p]
            fn.restype = c_int
        for fn in (lib.EVP_EncryptUpdate, lib.EVP_DecryptUpdate):
            fn.argtypes = [c_void_p, c_void_p, p_int, c_char_p, c_int]
            fn.restype = c_int

        self._ecb = lib.EVP_aes_128_ecb()
        self._ctr = lib.EVP_aes_128_ctr()
        self._ctx = lib.EVP_CIPHER_CTX_new()
        if not self._ctx:
            fail('TOOLS_DAMAGED')
        self._out_buf = (ctypes.c_char * (CHUNK + 64))()
        self._out_cap = CHUNK + 64

    @staticmethod
    def _load_libcrypto(dll_path=None):
        candidates = []
        if dll_path:
            candidates.append(Path(dll_path))
        exe_dir = Path(sys.executable).resolve().parent
        for name in ('libcrypto-3-x64.dll', 'libcrypto-3.dll', 'libcrypto-1_1-x64.dll', 'libcrypto-1_1.dll'):
            candidates.append(exe_dir / name)
            candidates.append(exe_dir / 'DLLs' / name)
        for cand in candidates:
            if cand.is_file():
                try:
                    return ctypes.CDLL(str(cand))
                except OSError:
                    pass
        for name in ('libcrypto-3-x64.dll', 'libcrypto-3.dll', 'libcrypto.so.3', 'libcrypto.dylib'):
            try:
                return ctypes.CDLL(name)
            except OSError:
                pass
        fail('TOOLS_DAMAGED')

    def _buf_for(self, n):
        if n > self._out_cap:
            self._out_buf = (ctypes.c_char * n)()
            self._out_cap = n
        return self._out_buf

    def ecb_encrypt(self, key16, data):
        out = self._buf_for(len(data) + 16)
        outlen = ctypes.c_int(0)
        if (self._lib.EVP_EncryptInit_ex(self._ctx, self._ecb, None, key16, None) != 1
                or self._lib.EVP_CIPHER_CTX_set_padding(self._ctx, 0) != 1
                or self._lib.EVP_EncryptUpdate(self._ctx, out, ctypes.byref(outlen), data, len(data)) != 1):
            fail('TOOLS_DAMAGED')
        return bytes(out[:outlen.value])

    def ecb_decrypt(self, key16, data):
        out = self._buf_for(len(data) + 16)
        outlen = ctypes.c_int(0)
        if (self._lib.EVP_DecryptInit_ex(self._ctx, self._ecb, None, key16, None) != 1
                or self._lib.EVP_CIPHER_CTX_set_padding(self._ctx, 0) != 1
                or self._lib.EVP_DecryptUpdate(self._ctx, out, ctypes.byref(outlen), data, len(data)) != 1):
            fail('TOOLS_DAMAGED')
        return bytes(out[:outlen.value])

    def ctr_crypt(self, key16, hi_u64, start_blk_u64, data):
        if not data:
            return b''
        iv = struct.pack('>QQ', hi_u64 & 0xFFFFFFFFFFFFFFFF, start_blk_u64 & 0xFFFFFFFFFFFFFFFF)
        out = self._buf_for(len(data) + 16)
        outlen = ctypes.c_int(0)
        if (self._lib.EVP_DecryptInit_ex(self._ctx, self._ctr, None, key16, iv) != 1
                or self._lib.EVP_DecryptUpdate(self._ctx, out, ctypes.byref(outlen), data, len(data)) != 1):
            fail('TOOLS_DAMAGED')
        return bytes(out[:outlen.value])

    def xts_crypt(self, key32, data, start_sector=0, *, encrypt=False):
        """Nintendo Switch NCA3 AES-128-XTS (0x200-byte sectors, big-endian 128-bit sector number as tweak)."""
        k1, k2 = key32[:16], key32[16:32]
        out = bytearray(len(data))
        sector = start_sector
        crypt_block = self.ecb_encrypt if encrypt else self.ecb_decrypt
        for sec_off in range(0, len(data), 0x200):
            tweak = self.ecb_encrypt(k2, struct.pack('>QQ', 0, sector))
            t_int = int.from_bytes(tweak, 'little')
            sec_end = min(sec_off + 0x200, len(data))
            for blk_off in range(sec_off, sec_end, 16):
                t_bytes = t_int.to_bytes(16, 'little')
                blk = data[blk_off:blk_off + 16]
                xored = bytes(a ^ b for a, b in zip(blk, t_bytes))
                crypted = crypt_block(k1, xored)
                out[blk_off:blk_off + 16] = bytes(a ^ b for a, b in zip(crypted, t_bytes))
                carry = t_int >> 127
                t_int = ((t_int << 1) & _MASK128) ^ (0x87 if carry else 0)
            sector += 1
        return bytes(out)


def get_aes():
    global _AES_BACKEND
    if _AES_BACKEND is None:
        _AES_BACKEND = AesBackend()
    return _AES_BACKEND


# ------------------------------------------------------------------ User-supplied keys (zero embedded seeds)
class KeySet:
    """In-memory key table loaded strictly from the player's own prod.keys (and optional title.keys)."""

    def __init__(self, keys=None):
        self._keys = dict(keys or {})

    @classmethod
    def from_files(cls, prod_keys_path, title_keys_path=None):
        ks = cls()
        ks._load_file(prod_keys_path, required=True)
        if title_keys_path is not None:
            ks._load_file(title_keys_path, required=False)
        if 'header_key' not in ks._keys or len(ks._keys['header_key']) != 32:
            fail('KEYS_INVALID')
        return ks

    def _load_file(self, path, *, required):
        try:
            raw = Path(path).read_text(encoding='utf-8-sig', errors='replace')
        except OSError:
            if required:
                fail('PROD_KEYS_NOT_FOUND')
            return
        for line in raw.splitlines():
            line = line.split('#', 1)[0].strip()
            if '=' not in line:
                continue
            name, val = line.split('=', 1)
            name = name.strip().lower()
            val = val.strip().replace(' ', '')
            if not name or len(val) not in (32, 64):
                continue
            try:
                blob = bytes.fromhex(val)
            except ValueError:
                continue
            if name not in self._keys:
                self._keys[name] = blob

    def get(self, name, length=16):
        val = self._keys.get(name.lower())
        return val if (val is not None and len(val) == length) else None

    def header_key(self):
        hk = self.get('header_key', 32)
        if hk is None:
            fail('KEYS_INVALID')
        return hk

    def titlekek(self, idx):
        name = f'titlekek_{idx:02x}'
        k = self.get(name, 16)
        if k is not None:
            return k
        # Derive strictly from user-supplied master_key_XX + titlekek_source if both exist in prod.keys
        mk = self.get(f'master_key_{idx:02x}', 16)
        src = self.get('titlekek_source', 16)
        if mk and src:
            k = get_aes().ecb_decrypt(mk, src)
            self._keys[name] = k
            return k
        fail('KEYS_OUTDATED')

    def key_area_key(self, kind, idx):
        name = f'key_area_key_{kind}_{idx:02x}'
        k = self.get(name, 16)
        if k is not None:
            return k
        # Derive strictly from user-supplied master_key_XX + *_source keys if all exist in prod.keys
        mk = self.get(f'master_key_{idx:02x}', 16)
        kek_src = self.get('aes_kek_generation_source', 16)
        key_src = self.get('aes_key_generation_source', 16)
        ka_src = self.get(f'key_area_key_{kind}_source', 16)
        if mk and kek_src and key_src and ka_src:
            aes = get_aes()
            t = aes.ecb_decrypt(mk, kek_src)
            t = aes.ecb_decrypt(t, ka_src)
            k = aes.ecb_decrypt(t, key_src)
            self._keys[name] = k
            return k
        fail('KEYS_OUTDATED')


# ------------------------------------------------------------------ File ranges, PFS0 / HFS0, Tickets
class Part:
    """A range of an open file."""

    def __init__(self, file, offset, size):
        self.file, self.offset, self.size = file, offset, size

    def read(self, offset, size, error='PACKAGE_DAMAGED'):
        if offset < 0 or size < 0 or offset + size > self.size:
            fail(error)
        self.file.seek(self.offset + offset)
        data = self.file.read(size)
        if len(data) != size:
            fail(error)
        return data

    def part(self, offset, size, error='PACKAGE_DAMAGED'):
        if offset < 0 or size < 0 or offset + size > self.size:
            fail(error)
        return Part(self.file, self.offset + offset, size)


class SectionSlice:
    """A sub-range of a decrypted (or plaintext) NCA section, matching Part's .size/.read() interface."""

    def __init__(self, section, offset, size):
        self._sec, self._off, self.size = section, offset, size

    def read(self, offset, size, error='PACKAGE_DAMAGED'):
        if offset < 0 or size < 0 or offset + size > self.size:
            fail(error)
        return self._sec.read(self._off + offset, size)


def entries(part, magic, error='PACKAGE_DAMAGED'):
    """{name: Part} of a PFS0 or HFS0."""
    head = part.read(0, 16, error)
    count, names_size = struct.unpack_from('<II', head, 4)
    width = {b'PFS0': 0x18, b'HFS0': 0x40}[magic]
    if head[:4] != magic or count > 65536 or names_size > 16 << 20:
        fail(error)
    table = part.read(16, count * width, error)
    names = part.read(16 + count * width, names_size, error)
    data = 16 + count * width + names_size
    out = {}
    for i in range(count):
        offset, size, at = struct.unpack_from('<QQI', table, i * width)
        name = names[at:].split(b'\0', 1)[0].decode('utf-8', 'replace')
        if not name or name in out:
            fail(error)
        out[name] = part.part(data + offset, size, error)
    return out


def entries_from_bytes(blob, magic=b'PFS0', error='PACKAGE_DAMAGED'):
    """Parse an in-memory PFS0 (used for decrypted ExeFS) returning {name: (offset_in_blob, size)}."""
    if len(blob) < 16 or blob[:4] != magic:
        fail(error)
    count, names_size = struct.unpack_from('<II', blob, 4)
    width = {b'PFS0': 0x18, b'HFS0': 0x40}[magic]
    data_start = 16 + count * width + names_size
    if count > 65536 or names_size > 16 << 20 or data_start > len(blob):
        fail(error)
    names = blob[16 + count * width:data_start]
    out = {}
    for i in range(count):
        off, size, at = struct.unpack_from('<QQI', blob, 16 + i * width)
        name = names[at:].split(b'\0', 1)[0].decode('utf-8', 'replace')
        if not name or name in out or data_start + off + size > len(blob):
            fail(error)
        out[name] = (data_start + off, size)
    return out


def contents(file, size):
    """The content files of one .xci or .nsp package."""
    whole = Part(file, 0, size)
    for start in (0, 0x1000):       # (0x1000: a full game card dump starts with the card's key area)
        if size > start + 0x200 and whole.read(start + 0x100, 4) == b'HEAD':
            at, = struct.unpack('<Q', whole.read(start + 0x130, 8))
            root = entries(whole.part(start + at, size - start - at), b'HFS0')
            if 'secure' not in root:
                fail('PACKAGE_DAMAGED')
            return entries(root['secure'], b'HFS0')
    return entries(whole, b'PFS0')


def parse_ticket(part):
    """Return (rights_id: bytes[16], title_key_type: int, enc_title_key: bytes[16]) or None if unrecognized."""
    if part.size < 4:
        return None
    sig_type, = struct.unpack('<I', part.read(0, 4))
    skip = _TIK_SIG_SKIP.get(sig_type)
    if skip is None or skip + 0x180 > part.size:
        return None
    d = part.read(skip, 0x180)
    return d[0x160:0x170], d[0x141], d[0x40:0x50]


# ------------------------------------------------------------------ NCA3 + Section + BKTR / AES-CTR-Ex
class Section:
    """One NCA3 section (plaintext or AES-128-CTR / AES-128-CTR-Ex decrypted on the fly)."""

    def __init__(self, part, start_in_nca, fs_header, *, encrypted=False, key=None):
        self.part = part
        self.size = part.size
        self.start_in_nca = start_in_nca
        self.fs = fs_header
        self.enc_type = fs_header[4]
        self.hi = struct.unpack_from('<Q', fs_header, 0x140)[0]
        self.encrypted = bool(encrypted and self.enc_type != 1)
        self.key = key
        if self.encrypted and self.enc_type not in (3, 4):
            fail('PACKAGE_LAYOUT_UNSUPPORTED')

    def read(self, offset, size, *, hi_override=None):
        if offset < 0 or size < 0 or offset + size > self.size:
            fail('PACKAGE_DAMAGED')
        if size == 0:
            return b''
        if not self.encrypted:
            return self.part.read(offset, size)
        hi = self.hi if hi_override is None else hi_override
        a = offset & ~15
        end = (offset + size + 15) & ~15
        avail = min(end - a, self.size - a)
        raw = self.part.read(a, avail)
        if len(raw) < end - a:
            raw += b'\0' * ((end - a) - len(raw))
        dec = get_aes().ctr_crypt(self.key, hi, (self.start_in_nca + a) >> 4, raw)
        lead = offset - a
        return dec[lead:lead + size]


class Content:
    """An NCA3 file (either already decrypted or decrypted in memory using user-supplied keys)."""

    def __init__(self, part, keys=None, tickets=None):
        self.part = part
        self._keys = keys
        self._tickets = tickets or {}
        self.sec_key = None
        raw_hdr = part.read(0, 0xC00)
        if raw_hdr[0x200:0x204] == b'NCA3':
            self.header = raw_hdr
            self.header_encrypted = False
        else:
            if keys is None:
                fail('INPUT_ENCRYPTED')
            dec_hdr = get_aes().xts_crypt(keys.header_key(), raw_hdr, 0, encrypt=False)
            if dec_hdr[0x200:0x204] != b'NCA3':
                fail('KEYS_INVALID')
            self.header = dec_hdr
            self.header_encrypted = True
        self.type = self.header[0x205]
        self.title = struct.unpack_from('<Q', self.header, 0x210)[0]

    def _ensure_sec_key(self):
        if not self.header_encrypted or self.sec_key is not None:
            return self.sec_key
        self.sec_key = self._unwrap_section_key(self._keys, self._tickets)
        return self.sec_key

    def _unwrap_section_key(self, keys, tickets):
        gen = max(self.header[0x206], self.header[0x220])
        idx = gen - 1 if gen > 0 else 0
        rights_id = self.header[0x230:0x240]
        if rights_id != b'\0' * 16:
            # Prefer a decrypted title key from title.keys if the user provided one
            tk = keys.get(rights_id.hex(), 16)
            if tk is not None:
                return tk
            tik = tickets.get(rights_id)
            if tik is None:
                fail('TITLE_KEY_MISSING')
            tk_type, enc_tk = tik
            if tk_type != 0:
                fail('PERSONALIZED_TICKET')
            return get_aes().ecb_decrypt(keys.titlekek(idx), enc_tk)
        kind = _KEY_AREA_KINDS.get(self.header[0x207], 'application')
        kak = keys.key_area_key(kind, idx)
        return get_aes().ecb_decrypt(kak, self.header[0x320:0x330])

    @staticmethod
    def header_is_plaintext(part):
        return part.size >= 0xC00 and part.read(0x200, 4) == b'NCA3'

    def _find_section(self, kind, hash_kind):
        for i in range(4):
            start, end = struct.unpack_from('<II', self.header, 0x240 + i * 0x10)
            if end <= start:
                continue
            fs = self.header[0x400 + i * 0x200:0x600 + i * 0x200]
            if fs[2] == kind and fs[3] == hash_kind:
                return i, start, end, fs
        return None

    def section_by_kind(self, kind, hash_kind):
        found = self._find_section(kind, hash_kind)
        if found is None:
            fail('PACKAGE_LAYOUT_UNSUPPORTED')
        i, start, end, fs = found
        if hashlib.sha256(fs).digest() != self.header[0x280 + i * 0x20:0x2A0 + i * 0x20]:
            fail('KEYS_INVALID' if self.header_encrypted else 'INPUT_ENCRYPTED')
        # Sparse or compressed layers are unsupported
        if struct.unpack_from('<H', fs, 0x170)[0] or struct.unpack_from('<Q', fs, 0x180)[0]:
            fail('PACKAGE_LAYOUT_UNSUPPORTED')
        start_bytes = start * 0x200
        size_bytes = (end - start) * 0x200
        key = self._ensure_sec_key() if (self.header_encrypted and fs[4] != 1) else None
        return Section(self.part.part(start_bytes, size_bytes), start_bytes, fs,
                       encrypted=self.header_encrypted, key=key)

    def is_update(self):
        found = self._find_section(0, 3)  # RomFS section
        if found is None:
            return False
        _, _, _, fs = found
        return struct.unpack_from('<Q', fs, 0x108)[0] != 0 or fs[4] == 4

    def exefs(self):
        sec = self.section_by_kind(1, 2)
        fs = sec.fs
        if struct.unpack_from('<I', fs, 0x2C)[0] != 2 or struct.unpack_from('<Q', fs, 0x108)[0]:
            fail('PACKAGE_LAYOUT_UNSUPPORTED')
        table_at, table_size, files_at, files_size = struct.unpack_from('<QQQQ', fs, 0x30)
        if table_size > 16 << 20 or files_size > 128 << 20:
            fail('PACKAGE_DAMAGED')
        if hashlib.sha256(sec.read(table_at, table_size)).digest() != fs[8:0x28]:
            fail('KEYS_INVALID' if self.header_encrypted else 'INPUT_ENCRYPTED')
        pfs_blob = sec.read(files_at, files_size)
        parsed = entries_from_bytes(pfs_blob, b'PFS0')
        return {name: SectionSlice(sec, files_at + off, sz) for name, (off, sz) in parsed.items()}


def image_range(fs):
    """Where the RomFS itself is in a section: the last of the six IVFC levels."""
    if fs[8:12] != b'IVFC' or struct.unpack_from('<I', fs, 0x14)[0] != 7:
        fail('PACKAGE_LAYOUT_UNSUPPORTED')
    return struct.unpack_from('<QQ', fs, 0x18 + 5 * 0x18)


def _romfs_header_valid(header80, romfs_size):
    return len(header80) >= 8 and struct.unpack_from('<Q', header80, 0)[0] == 0x50 and romfs_size >= 0x50


class Game:
    """The base game with its update: exefs {name: Slice}, size and blocks() of the patched RomFS."""

    def __init__(self, base, update):
        self.exefs = update.exefs()
        self.base = base.section_by_kind(0, 3)
        self.update = update.section_by_kind(0, 3)
        base_at, base_sz = image_range(self.base.fs)
        if not _romfs_header_valid(self.base.read(base_at, 0x50), base_sz):
            fail('KEYS_INVALID' if base.header_encrypted else 'INPUT_ENCRYPTED')
        self.start, self.size = image_range(self.update.fs)
        self._load_bktr()
        # Validate the merged RomFS header before streaming 28 GB
        hdr80 = self._read_patched(self.start, 0x50)
        if not _romfs_header_valid(hdr80, self.size):
            fail('KEYS_INVALID' if update.header_encrypted else 'INPUT_ENCRYPTED')

    def _parse_bucket_tree(self, header_offset, entry_fmt, entry_size, max_per_page, err_bad_dec):
        fs = self.update.fs
        at, size = struct.unpack_from('<QQ', fs, header_offset)
        magic, _, count = struct.unpack_from('<4sII', fs, header_offset + 0x10)
        if magic != b'BKTR' or not count or size > TABLE_LIMIT or size < NODE:
            fail('PACKAGE_DAMAGED')
        pages = -(-count // max_per_page)
        if pages > (NODE - 0x10) // 8:
            fail('PACKAGE_LAYOUT_UNSUPPORTED')
        table = self.update.read(at, size, hi_override=self.update.hi)
        if len(table) < NODE * (pages + 1):
            fail('PACKAGE_DAMAGED')
        _, have, end_off = struct.unpack_from('<IIQ', table, 0)
        if have == 0 or have > (NODE - 0x10) // 8 or len(table) < NODE * (have + 1):
            fail(err_bad_dec)
        rows = []
        for page in range(have):
            head = NODE * (page + 1)
            _, n, _ = struct.unpack_from('<IIQ', table, head)
            if n > max_per_page:
                fail(err_bad_dec)
            for j in range(n):
                rows.append(struct.unpack_from(entry_fmt, table, head + 0x10 + j * entry_size))
        if not rows or rows[0][0] != 0:
            fail(err_bad_dec)
        starts = [r[0] for r in rows]
        if any(a >= b for a, b in zip(starts, starts[1:] + [end_off])):
            fail(err_bad_dec)
        return at, end_off, rows

    def _load_bktr(self):
        err = 'KEYS_INVALID' if self.update.encrypted else 'INPUT_ENCRYPTED'
        at, self.end, self.table = self._parse_bucket_tree(0x100, '<QQI', 0x14, PIECES, err)
        if any(t[2] > 1 for t in self.table) or self.start + self.size > self.end:
            fail('PACKAGE_DAMAGED')
        self.update_data_end = at

        # AES-CTR-Ex subsection table (required whenever update RomFS is encrypted)
        self.ctrex_offs = []
        self.ctrex_gens = []
        self.ctrex_end = 0
        if self.update.encrypted:
            _, self.ctrex_end, xrows = self._parse_bucket_tree(0x120, '<QII', 0x10, CTREX_PIECES, 'KEYS_INVALID')
            self.ctrex_offs = [r[0] for r in xrows]
            self.ctrex_gens = [r[2] for r in xrows]

    def _read_update_storage(self, phys_off, length):
        if phys_off + length > self.update_data_end:
            fail('PACKAGE_DAMAGED')
        if not self.update.encrypted:
            return self.update.read(phys_off, length)
        out = bytearray()
        cur = phys_off
        rem = length
        hi_upper = self.update.hi & 0xFFFFFFFF00000000
        while rem > 0:
            idx = bisect_right(self.ctrex_offs, cur) - 1
            if idx < 0:
                fail('PACKAGE_DAMAGED')
            sub_end = self.ctrex_offs[idx + 1] if (idx + 1 < len(self.ctrex_offs)) else self.ctrex_end
            take = min(rem, sub_end - cur)
            if take <= 0:
                fail('PACKAGE_DAMAGED')
            hi_sub = hi_upper | self.ctrex_gens[idx]
            out += self.update.read(cur, take, hi_override=hi_sub)
            cur += take
            rem -= take
        return bytes(out)

    def _read_patched(self, off, length):
        out = bytearray()
        rem = length
        cur = off
        starts = [t[0] for t in self.table]
        while rem > 0:
            idx = bisect_right(starts, cur) - 1
            if idx < 0:
                fail('PACKAGE_DAMAGED')
            at, source_at, source = self.table[idx]
            seg_end = self.table[idx + 1][0] if (idx + 1 < len(self.table)) else self.end
            take = min(rem, seg_end - cur)
            if take <= 0:
                fail('PACKAGE_DAMAGED')
            phys = source_at + (cur - at)
            out += self._read_update_storage(phys, take) if source else self.base.read(phys, take)
            cur += take
            rem -= take
        return bytes(out)

    def blocks(self):
        """Stream the patched RomFS from start to end in CHUNK-sized blocks."""
        first, last = self.start, self.start + self.size
        for (at, source_at, source), nxt in zip(self.table, self.table[1:] + [(self.end, 0, 0)]):
            here, stop = max(at, first), min(nxt[0], last)
            while here < stop:
                n = min(CHUNK, stop - here)
                phys = source_at + (here - at)
                yield self._read_update_storage(phys, n) if source else self.base.read(phys, n)
                here += n


def package_files(folder):
    """The .xci / .nsp files at the top of the folder; COMPRESSED_PACKAGES when only compressed files exist."""
    files = sorted(p for p in Path(folder).iterdir() if p.is_file() and not p.is_symlink())
    found = [p for p in files if p.suffix.lower() in PACKAGES]
    if not found and any(p.suffix.lower() in COMPRESSED for p in files):
        fail('COMPRESSED_PACKAGES')
    return found


def open_game(files, keys=None):
    """Open base + update .xci / .nsp files (plaintext or encrypted with user-supplied KeySet)."""
    all_entries = []
    tickets = {}
    for f in files:
        f.seek(0, 2)
        ents = contents(f, f.tell())
        all_entries.append(ents)
        for name, part in ents.items():
            if name.lower().endswith('.ncz'):
                fail('COMPRESSED_PACKAGES')
            if name.lower().endswith('.tik'):
                parsed = parse_ticket(part)
                if parsed is not None:
                    rid, tk_type, enc_tk = parsed
                    if rid not in tickets or tk_type == 0:
                        tickets[rid] = (tk_type, enc_tk)

    programs, encrypted, others = [], False, False
    for ents in all_entries:
        for name, part in ents.items():
            if not name.lower().endswith('.nca'):
                continue
            if not Content.header_is_plaintext(part):
                if keys is None:
                    encrypted = True
                    continue
            content = Content(part, keys=keys, tickets=tickets)
            if content.type == 0:
                if (content.title & FAMILY) == TITLE:
                    programs.append(content)
                else:
                    others = True

    bases = [c for c in programs if not c.is_update()]
    updates = [c for c in programs if c.is_update()]
    if len(bases) > 1 or len(updates) > 1:
        fail('NEED_ONE_GAME_ONE_UPDATE')
    if not bases or not updates:
        if encrypted:
            fail('INPUT_ENCRYPTED')
        if not programs:
            fail('WRONG_GAME' if others else 'PACKAGE_DAMAGED')
        fail('MISSING_BASE_GAME' if updates else 'MISSING_UPDATE')
    return Game(bases[0], updates[0])
