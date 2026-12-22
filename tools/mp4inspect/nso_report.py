#!/usr/bin/env python3
"""MP4-01B local ExeFS metadata only. No raw code or asset output.
Pure Python LZ4 block decoder is bundled to avoid local pip requirements.
"""
import argparse
import collections
import hashlib
from pathlib import Path
import struct
import sys

MAX_IMAGE = 1536 * 1024 * 1024
MAX_COMPRESSED_FILE = 1536 * 1024 * 1024
U32 = lambda data, off: struct.unpack_from('<I', data, off)[0]
U64 = lambda data, off: struct.unpack_from('<Q', data, off)[0]

class InvalidNSO(Exception):
    pass


def lz4_decompress_block(data, expected):
    if expected > MAX_IMAGE or expected < 0:
        raise InvalidNSO('segment exceeds safe decompression limit')
    dest = bytearray()
    pos = 0
    while pos < len(data):
        token = data[pos]
        pos += 1
        lit = token >> 4
        if lit == 15:
            while True:
                if pos >= len(data):
                    raise InvalidNSO('truncated literal length')
                b = data[pos]; pos += 1
                lit += b
                if b != 255: break
        if pos + lit > len(data) or len(dest) + lit > expected:
            raise InvalidNSO('invalid literal length')
        dest.extend(data[pos:pos + lit]); pos += lit
        if pos == len(data): break
        if pos + 2 > len(data): raise InvalidNSO('truncated match offset')
        offset = int.from_bytes(data[pos:pos + 2], 'little'); pos += 2
        if offset == 0 or offset > len(dest): raise InvalidNSO('invalid match offset')
        match = (token & 15) + 4
        if (token & 15) == 15:
            while True:
                if pos >= len(data): raise InvalidNSO('truncated match length')
                b = data[pos]; pos += 1
                match += b
                if b != 255: break
        if len(dest) + match > expected: raise InvalidNSO('invalid match length')
        # Repeated offset patterns can overlap; copying a bounded chunk handles that.
        while match:
            n = min(offset, match)
            dest.extend(dest[-offset:][:n])
            match -= n
    if len(dest) != expected:
        raise InvalidNSO('decompressed segment size mismatch')
    return dest


def bounded_span(image, offset, size):
    if offset < 0 or size < 0 or offset + size > len(image):
        raise InvalidNSO('out-of-range dynamic table or relocation')
    return memoryview(image)[offset:offset + size]


def parse_nso(path):
    st = path.stat()
    if st.st_size < 0x100 or st.st_size > MAX_COMPRESSED_FILE:
        raise InvalidNSO('invalid module size')
    with path.open('rb') as src: raw = src.read()
    if raw[:4] != b'NSO0': raise InvalidNSO('module is not NSO0')
    flags = U32(raw, 0xc)
    build = raw[0x40:0x60].hex()  # full 32-byte ID, never just a prefix
    segments = []
    for i, name in enumerate(('text', 'rodata', 'data')):
        file_off, mem_off, uncomp = struct.unpack_from('<III', raw, 0x10 + 16 * i)
        compressed_size = U32(raw, 0x60 + i * 4)
        size = compressed_size if flags & (1 << i) else uncomp
        if uncomp > MAX_IMAGE or file_off + size > len(raw):
            raise InvalidNSO('segment is truncated or exceeds safe size')
        data = raw[file_off:file_off + size]
        if flags & (1 << i):
            data = lz4_decompress_block(data, uncomp)
        if mem_off + len(data) > MAX_IMAGE:
            raise InvalidNSO('memory image exceeds safe size')
        segments.append((name, mem_off, data))
    bss = U32(raw, 0x3c)
    end = max(x[1] + len(x[2]) for x in segments)
    mem_size = (end + bss + 4095) & ~4095
    if mem_size > MAX_IMAGE: raise InvalidNSO('total memory image exceeds safe size')
    image = bytearray(mem_size)
    for name, off, data in segments:
        image[off:off + len(data)] = data
    segstats = [(name, off, len(data)) for name, off, data in segments]
    modptr = U32(image, 4)
    if bytes(bounded_span(image, modptr, 4)) != b'MOD0':
        raise InvalidNSO('missing MOD0 header')
    dynamic = modptr + struct.unpack_from('<i', image, modptr + 4)[0]
    dyn = {}
    needed = []
    for i in range(65536):
        off = dynamic + 16 * i
        entry = bounded_span(image, off, 16)
        tag, val = struct.unpack_from('<QQ', entry)
        if tag == 0: break
        if tag == 1: needed.append(val)
        dyn.setdefault(tag, val)
    else:
        raise InvalidNSO('unterminated dynamic table')

    def cstr(off):
        if off < 0 or off >= len(image): raise InvalidNSO('string outside image')
        end = image.find(0, off, min(len(image), off + 4096))
        if end < 0: raise InvalidNSO('unterminated needed-library name')
        return image[off:end].decode('utf-8', 'replace')
    libs = [cstr(dyn[5] + n) for n in needed] if 5 in dyn else []
    # Counting uses DT_HASH nchain, not guesses. GNU_HASH-only means unknown.
    sym_count = imports = exports = None
    if 4 in dyn and 6 in dyn and 5 in dyn:
        nchain = U32(bounded_span(image, dyn[4], 8), 4)
        if nchain > 10000000: raise InvalidNSO('unreasonable symbol count')
        base = dyn[6]
        bounded_span(image, base, 24 * nchain)
        sym_count = nchain
        imports = exports = 0
        for i in range(nchain):
            name, info, other, section = struct.unpack_from('<IBBH', image, base + 24 * i)
            if name == 0: continue
            if section == 0: imports += 1
            else: exports += 1
    histogram = collections.Counter()
    relr_entries = 0
    if 36 in dyn:
        size = dyn.get(35, 0)
        if size % 8: raise InvalidNSO('invalid RELR size')
        n = size // 8
        if n > 50000000: raise InvalidNSO('unreasonable RELR size')
        bounded_span(image, dyn[36], size)
        for i in range(n):
            word = U64(image, dyn[36] + 8 * i)
            relr_entries += 1 if word & 1 == 0 else (word >> 1).bit_count()
        histogram[1027] += relr_entries
    for addr_tag, size_tag in ((7, 8), (23, 2)):
        if addr_tag not in dyn: continue
        size = dyn.get(size_tag, 0)
        if size % 24: raise InvalidNSO('invalid RELA table size')
        if size > 24 * 50000000: raise InvalidNSO('unreasonable RELA size')
        base = dyn[addr_tag]
        bounded_span(image, base, size)
        for i in range(size // 24):
            rinfo = U64(image, base + 24 * i + 8)
            histogram[rinfo & 0xffffffff] += 1
    return dict(build=build, filesize=st.st_size, image=mem_size,
                segments=segstats, bss=bss, libs=libs,
                syms=sym_count, imports=imports, exports=exports,
                hash_table=('DT_HASH' if 4 in dyn else ('DT_GNU_HASH_ONLY' if 0x6ffffef5 in dyn else 'missing')),
                relr_entries=relr_entries, reloc=dict(sorted(histogram.items())))


def run(root):
    print('MP4-01B ExeFS metadata report (no executable code, assets or keys)')
    print('program_family=010019a01e2f2000 (verified in MP4-01A)')
    known = set()
    for version in ('base', 'update'):
        folder = root / version
        if not folder.is_dir(): raise InvalidNSO('missing private ExeFS directory')
        names = sorted(p.name for p in folder.iterdir() if p.is_file())
        print(f'version={version} module_names={",".join(names)}')
        if 'main' not in names: raise InvalidNSO('missing main module')
        for name in names:
            path = folder / name
            if name == 'main.npdm':
                print(f'  main.npdm size={path.stat().st_size} sha256={hashlib.sha256(path.read_bytes()).hexdigest()}')
                continue
            if name != 'main' and name != 'sdk' and name != 'rtld' and not (name.startswith('subsdk') and name[6:].isdigit()):
                raise InvalidNSO('unexpected ExeFS item')
            meta = parse_nso(path)
            known.add((version, name))
            print(f'  module={name} build_id={meta["build"]} file_size={meta["filesize"]} memory_size={meta["image"]}')
            print('    segments=' + ','.join(f'{s}@0x{off:x}+0x{size:x}' for s,off,size in meta['segments']) + f' bss=0x{meta["bss"]:x}')
            print(f'    symbols={meta["syms"] if meta["syms"] is not None else "unknown"} imports={meta["imports"] if meta["imports"] is not None else "unknown"} exports={meta["exports"] if meta["exports"] is not None else "unknown"} symbol_table={meta["hash_table"]}')
            print(f'    relocations={meta["reloc"]} relr_sites={meta["relr_entries"]}')
            print(f'    needed_libraries={meta["libs"]}')
    if ('base', 'main') not in known or ('update', 'main') not in known:
        raise InvalidNSO('both versions require main')
    print('INSPECTION SUCCESS: metadata only. The private extracted ExeFS folders remain on this PC.')
    print('Do NOT upload the scratch folder. Share only this metadata report.')


def main():
    parser = argparse.ArgumentParser(description='Private MP4 ExeFS metadata only')
    parser.add_argument('scratch_dir', type=Path)
    args = parser.parse_args()
    try: run(args.scratch_dir)
    except (InvalidNSO, OSError, ValueError, struct.error, MemoryError) as e:
        # Avoid printing exception object or full filesystem paths.
        print(f'INSPECTION FAILED: {type(e).__name__}. Inspect stage/local logs; do not share game files.', file=sys.stderr)
        return 1
    return 0

if __name__ == '__main__':
    sys.exit(main())
