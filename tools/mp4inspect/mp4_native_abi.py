#!/usr/bin/env python3
"""MP4-03B: link an ID-corrected Windows game library and inspect its ABI offline.

Generated C/COFF/DLL, entry object, linker response files and diagnostic logs
remain under the user's local-private folder. Never load a DLL or execute game code.
"""
import argparse
import hashlib
import json
import mmap
import os
from pathlib import Path
import re
import subprocess
import sys

from mp4_host import HOST_MODULE, exe_imports, host_status, implib_path
from mp4_native_compile import (MODULES, CompileError, sha, flags, private_location,
                                validate_generation, compiler_executable,
                                check_toolchain, link_library)

class AbiError(Exception):
    pass


def checked(data, start, size):
    if start < 0 or size < 0 or start + size > len(data):
        raise AbiError('PE_BOUNDS_INVALID')
    return data[start:start+size]


def u16(data, off):
    return int.from_bytes(checked(data, off, 2), 'little')


def u32(data, off):
    return int.from_bytes(checked(data, off, 4), 'little')


def cstring(data, off, maxlen=256):
    buf = checked(data, off, min(maxlen, len(data)-off))
    if b'\0' not in buf:
        raise AbiError('PE_STRING_INVALID')
    return buf.split(b'\0', 1)[0].decode('ascii', errors='strict')


def pe_metadata(data):
    """Offline PE+ export/import names only; no DLL load or runtime relocation."""
    if checked(data, 0, 2) != b'MZ':
        raise AbiError('PE_DOS_HEADER_INVALID')
    pe = u32(data, 0x3c)
    if checked(data, pe, 4) != b'PE\0\0':
        raise AbiError('PE_SIGNATURE_INVALID')
    if u16(data, pe+4) != 0x8664 or not (u16(data, pe+22) & 0x2000):
        raise AbiError('PE_NOT_X64_DLL')
    sections = u16(data, pe+6)
    opt_size = u16(data, pe+20)
    opt = pe + 24
    if u16(data, opt) != 0x20b:
        raise AbiError('PE_NOT_PE32_PLUS')
    if opt_size < 128 or sections < 1 or sections > 96:
        raise AbiError('PE_OPTIONAL_OR_SECTION_COUNT_INVALID')
    checked(data, opt, opt_size)
    directory = opt + 112
    sectab = opt + opt_size
    segs=[]
    for i in range(sections):
        s = sectab + 40*i
        checked(data, s, 40)
        segs.append((u32(data,s+12),u32(data,s+16),u32(data,s+20)))

    def raw(rva, amount=1):
        for va, n, fileoff in segs:
            if va <= rva and rva - va + amount <= n:
                pos = fileoff + rva - va
                checked(data, pos, amount)
                return pos
        raise AbiError('PE_RVA_UNMAPPED')

    export_rva, export_size = u32(data,directory), u32(data,directory+4)
    import_rva, import_size = u32(data,directory+8), u32(data,directory+12)
    exports=[]
    if export_rva and export_size:
        e = raw(export_rva, 40)
        names_n = u32(data,e+24)
        name_table_rva = u32(data,e+32)
        if names_n > 100000:
            raise AbiError('PE_EXPORT_COUNT_EXCESSIVE')
        table = raw(name_table_rva, names_n*4)
        for i in range(names_n):
            addr = u32(data,table+i*4)
            exports.append(cstring(data,raw(addr)))
    imports=[]
    if import_rva and import_size:
        for i in range(min(512, max(1,import_size//20))):
            desc = raw(import_rva+i*20, 20)
            if checked(data,desc,20) == b'\0'*20:
                break
            name_rva = u32(data,desc+12)
            if not name_rva:
                raise AbiError('PE_IMPORT_DESCRIPTOR_INVALID')
            imports.append(cstring(data,raw(name_rva)).lower())
        else:
            raise AbiError('PE_IMPORT_COUNT_EXCESSIVE')
    return set(exports), set(imports)


def make_runtime_id(source, private_out, make_exe):
    """Ask the real GNU Makefile for the exact ID embedded in the Windows EXE. An installation's Prepare files
    (mp4_bundle.py: no Makefile there) give the same ID computed from the bundled generator files."""
    from mp4_bundle import BundleError, is_bundle, verify as verify_bundle
    if is_bundle(source):
        try:
            return verify_bundle(source, full=False)['gamelib_id']
        except BundleError as e:
            raise AbiError(str(e)) from None
    extra = private_out / 'abi-id.private.mk'
    text = ".PHONY: mp4_03b_print_abi_id\nmp4_03b_print_abi_id:\n\t@printf '%s\\n' '$(GAMELIB_ID)'\n"
    if extra.exists():
        if extra.is_symlink() or extra.read_text(encoding='ascii') != text:
            raise AbiError('MAKE_ID_OVERLAY_CHANGED')
    else:
        pending = extra.with_suffix('.pending')  # (AUD01-017: written whole or not at all)
        pending.write_text(text, encoding='ascii')
        pending.replace(extra)
    cmd=[str(make_exe), '-s', '--no-print-directory', '-f', 'Makefile', '-f', str(extra).replace('\\','/'), 'mp4_03b_print_abi_id']
    try:
        p=subprocess.run(cmd,cwd=source,capture_output=True,text=True,timeout=90,errors='replace')
    except (OSError,subprocess.TimeoutExpired):
        raise AbiError('MAKE_ID_UNAVAILABLE') from None
    value=p.stdout.strip()
    if p.returncode != 0 or not re.fullmatch(r'[0-9a-f]{16}',value):
        raise AbiError('RUNTIME_ID_UNAVAILABLE')
    return value


def full_library_id(private, source, out, make_exe):
    registry=json.loads((source/'tools/mp4inspect/build_registry.json').read_text(encoding='utf-8'))
    build_id_path=private/'MP4-02B-generated/update/first-run/main/main_build_id.txt'
    if build_id_path.is_symlink() or not build_id_path.is_file():
        raise AbiError('MISSING_PRIVATE_BUILD_ID')
    build_id=build_id_path.read_text(encoding='ascii').strip()
    if not re.fullmatch('[0-9A-Fa-f]{16,80}',build_id):
        raise AbiError('INVALID_PRIVATE_BUILD_ID')
    prefix=build_id[:16].upper()
    if prefix.lower()!=registry['update']['main'][:16].lower():
        raise AbiError('MAIN_BUILD_ID_REGISTRY_MISMATCH')
    return make_runtime_id(source,out,make_exe)+'-'+prefix


def prior_objects(private,source,units,cc):
    """Verify every 03A object against its own source, config and cached hash."""
    base=private/'MP4-03A-built'/'update'
    if base.is_symlink() or not base.is_dir():
        raise AbiError('MISSING_03A_OBJECT_DIRECTORY')
    cfg=hashlib.sha256((sha(source/'runtime/cpu.h')+sha(source/'runtime/simd.h')+
                        sha(source/'runtime/simd_fp.h')+'\0'.join(flags(source))+str(cc)).encode('utf-8')).hexdigest()
    objects=[]
    for module,cs in units:
        obj=base/'obj'/module/(cs.stem+'.o')
        stamp=obj.with_suffix('.stamp.json')
        if obj.is_symlink() or stamp.is_symlink() or not obj.is_file() or not stamp.is_file():
            raise AbiError('UNVERIFIED_03A_OBJECT_INVENTORY')
        try:
            info=json.loads(stamp.read_text(encoding='utf-8'))
        except (OSError,ValueError):
            raise AbiError('UNVERIFIED_03A_OBJECT_STAMP') from None
        if info != {'source_hash':sha(cs),'config':cfg,'object_hash':sha(obj)}:
            raise AbiError('03A_OBJECT_STAMP_OR_HASH_MISMATCH')
        objects.append(obj)
    return objects


def build_entry(cc,source,out,identity):
    entry=source/'tools/gamelib_entry.c'
    obj=out/'gamelib_entry.o'
    stamp=out/'gamelib_entry.stamp.json'
    config=hashlib.sha256((identity+sha(entry)+sha(source/'runtime/gamelib.h')+
                           '\0'.join(flags(source))+str(cc)).encode('utf-8')).hexdigest()
    if obj.is_file() and stamp.is_file() and not (obj.is_symlink() or stamp.is_symlink()):
        try:
            record=json.loads(stamp.read_text(encoding='ascii'))
            if record=={'config':config,'object_hash':sha(obj)}:
                return obj, 'CACHED'
        except (OSError,ValueError):
            pass
    if obj.is_symlink() or stamp.is_symlink():
        raise AbiError('ENTRY_OUTPUT_SYMLINK')
    temp=out/'gamelib_entry.o.part'
    temp.unlink(missing_ok=True)
    # Clang expects a literal double-quoted C string inside the macro value.
    definition='-DGAMELIB_ID="'+identity+'"'
    cmd=[str(cc),*flags(source),definition,'-c',str(entry),'-o',str(temp)]
    try:
        proc=subprocess.run(cmd,capture_output=True,text=True,errors='replace')
    except OSError:
        raise AbiError('ENTRY_COMPILER_UNAVAILABLE') from None
    (out/'entry-compiler.private.log').write_text((proc.stdout or '')+(proc.stderr or ''),encoding='utf-8',errors='replace')
    if proc.returncode or not temp.is_file() or temp.stat().st_size==0:
        temp.unlink(missing_ok=True)
        raise AbiError('ENTRY_COMPILE_FAILED')
    os.replace(temp,obj)
    stamp.write_text(json.dumps({'config':config,'object_hash':sha(obj)})+'\n',encoding='ascii')
    return obj, 'COMPILED'


def inspect_dll(path,identity):
    if path.is_symlink() or not path.is_file():
        raise AbiError('DLL_MISSING_OR_SYMLINKED')
    with path.open('rb') as fp:
        with mmap.mmap(fp.fileno(),0,access=mmap.ACCESS_READ) as data:
            exports,imports=pe_metadata(data)
            embedded = data.find(identity.encode('ascii')+b'\0')>=0
    # MP4-ID1: host_import only when this program file (mp4recomp.exe) is the one .exe it imports
    status = host_status(imports)
    return {'export': 'lasgame_tables' in exports,
            'host_import': status == 'OK',
            'host_module': ','.join(exe_imports(imports)) or 'NONE',
            'host_status': status,
            'embedded_id': embedded,
            'external_import_modules': len(imports)}


def report_text(status,metadata=None,error=''):
    metadata=metadata or {}
    lines=[
        'MP4-03B static Windows game-library ABI integration: MP4-0.1.12',
        'version=update; project=MP4ReCOMP; modules=main,sdk,subsdk0',
        'game_execution=none; dll_load=none; private_game_material=local_only',
        'ABI=2; expected_modules=3; entry_export=lasgame_tables',
        'module_objects_verified='+str(metadata.get('objects',0)),
        'entry_identity='+metadata.get('identity','NOT_VERIFIED'),
        'entry_object='+metadata.get('entry','NOT_ATTEMPTED'),
        'native_link='+metadata.get('link','NOT_ATTEMPTED'),
        'pe_export='+metadata.get('export','NOT_CHECKED'),
        'pe_host_import='+metadata.get('host_import','NOT_CHECKED'),
        'pe_embedded_identity='+metadata.get('embedded_id','NOT_CHECKED'),
        'local_dll_sidecar='+metadata.get('sidecar','NOT_WRITTEN'),
        'known_lift_blockers=STG:1; computed_branch_fallback_events:239',
        'boot_gate=BLOCKED_BY_UNIMPLEMENTED_MP4_GAME_VERSION_SELECTION',
        'guest_base_addresses=PROVISIONAL_NOT_BOOT_VALIDATED',
        'runtime_tables=NOT_CALLED_OR_INSPECTED_IN_MEMORY',
        'result='+status,
        'error_category='+error if error else 'error_category=none',
        'LIMITATION: static PE checks and correct ID do not prove safe loading, relocation, execution, rendering, or game correctness.',
        'DO NOT UPLOAD: DLL, objects, generated C, private logs, game packages, keys, ExeFS, or saves.',
    ]
    return '\n'.join(lines)+'\n'


def run(private,source,report,clang,make):
    if report.exists() or report.is_symlink():
        raise AbiError('REPORT_ALREADY_EXISTS')
    private,source=private_location(private,source)
    if not (source/'.git').is_dir():
        raise AbiError('SOURCE_NOT_GIT')
    if source in report.resolve().parents:
        raise AbiError('REPORT_INSIDE_SOURCE')
    units,_=validate_generation(private)
    out=private/'MP4-03B-abi'/'update'
    if out.is_symlink():
        raise AbiError('ABI_OUTPUT_SYMLINKED')
    out.mkdir(parents=True,exist_ok=True)
    identity=full_library_id(private,source,out,make)
    report_meta={'identity':'MATCHED_RUNTIME_ID'}
    try:
        objects=prior_objects(private,source,units,clang)
        report_meta['objects']=len(objects)
        entry,status=build_entry(clang,source,out,identity)
        report_meta['entry']=status
        dll=out/'lasgame-mp4-03b.dll'
        if dll.exists():
            raise AbiError('ABI_DLL_ALREADY_EXISTS_NO_OVERWRITE')
        implib=implib_path(source)
        result=link_library(clang,[*objects,entry],implib,dll,out)
        report_meta['link']=result
        if result!='LINKED':
            raise AbiError('ABI_RELINK_'+result)
        ins=inspect_dll(dll,identity)
        report_meta['export']='PRESENT' if ins['export'] else 'MISSING'
        report_meta['host_import']='PRESENT' if ins['host_import'] else 'MISSING'
        report_meta['embedded_id']='VERIFIED' if ins['embedded_id'] else 'MISSING'
        if not all((ins['export'],ins['host_import'],ins['embedded_id'])):
            raise AbiError('ABI_STATIC_CONTRACT_MISMATCH')
        sidecar=Path(str(dll)+'.id')
        if sidecar.is_symlink() or sidecar.exists():
            raise AbiError('ABI_SIDECAR_ALREADY_EXISTS')
        sidecar.write_text(identity+'\n',encoding='ascii')
        report_meta['sidecar']='CREATED'
        report.write_text(report_text('ABI_STATIC_PASS_BOOT_BLOCKED',report_meta),encoding='utf-8')
        return 0
    except AbiError as exc:
        report.write_text(report_text('ABI_STATIC_BLOCKER',report_meta,str(exc)),encoding='utf-8')
        return 1


def main():
    p=argparse.ArgumentParser(description='Offline MP4 native library ABI relink/validation; never LoadLibrary')
    p.add_argument('local_private',type=Path)
    p.add_argument('--source',required=True,type=Path)
    p.add_argument('--report',required=True,type=Path)
    p.add_argument('--clang',required=True)
    p.add_argument('--make',required=True)
    args=p.parse_args()
    try:
        cc=compiler_executable(args.clang)
        check_toolchain(cc)
        return run(args.local_private,args.source,args.report,cc,args.make)
    except (CompileError,AbiError,OSError,ValueError,KeyError) as exc:
        category=str(exc) if isinstance(exc,(CompileError,AbiError)) else 'INVALID_PRIVATE_METADATA_OR_IO'
        print('[03B] SAFE PREFLIGHT FAILURE: '+category,file=sys.stderr)
        return 1

if __name__=='__main__':
    raise SystemExit(main())
