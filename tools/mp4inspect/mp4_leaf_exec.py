#!/usr/bin/env python3
"""MP4-03E: one isolated translated AArch64 RET leaf, never game boot.

Select ONLY a fully verified generated C body that consists of FN_ENTER and
return. Host rechecks actual mapped guest opcode and ABI in the child process.
All raw game material, selected addresses, private logs and DLL stay local.
"""
import argparse
from pathlib import Path
import re
import subprocess
import os
import sys
import json
import mmap
import struct

from mp4_runtime_probe import verify_input, safe_file, ProbeError
from mp4_native_compile import validate_generation, CompileError
from mp4_native_abi import full_library_id, inspect_dll, AbiError

MODULES = ('sdk', 'subsdk0', 'main')
# Actual gen.py emits the entry label L_<address>:; before the first instruction.
# Match just the function ENTRY prefix, not the final brace: a RET at entry is
# safe even if the discovery range includes unreachable later instruction sites.
ENTRY = re.compile(rb'(?m)^void f_([0-9a-f]+)\(Cpu \*c\) \{[ \t\r\n]*FN_ENTER\(0x\1ull\);')
ADDR = re.compile(rb'0x([0-9a-f]+)ull')
PTR = re.compile(rb'(?<![A-Za-z0-9_])f_([0-9a-f]+)(?![A-Za-z0-9_])')
MODULE_BASE = {'main':0x7000000000,'sdk':0x7008000000,'subsdk0':0x700a000000}
RET_OPCODE = 0xD65F03C0
NOP_OPCODE = 0xD503201F

class LeafError(Exception):
    pass


def table_addresses(table_path, module):
    table=safe_file(table_path).read_bytes()
    marker_a=b'const uint64_t '+module.encode('ascii')+b'_fn_addrs[] = {'
    marker_p=b'const GuestFn '+module.encode('ascii')+b'_fn_ptrs[] = {'
    if marker_a not in table or marker_p not in table:
        raise LeafError('GENERATED_FUNCTION_TABLE_INVALID')
    addrs=table.split(marker_a,1)[1].split(b'};',1)[0]
    ptrs=table.split(marker_p,1)[1].split(b'};',1)[0]
    a=[int(x,16) for x in ADDR.findall(addrs)]
    f=[int(x,16) for x in PTR.findall(ptrs)]
    if not a or len(a)!=len(f) or len(a)>1000000 or a!=f or a!=sorted(set(a)):
        raise LeafError('GENERATED_FUNCTION_TABLE_INVALID')
    return set(a)


def first_ops(private, module, address, cache):
    # Only local user-owned NSO data is decoded. No instruction bytes or
    # addresses are written to public logs/reports.
    if module not in cache:
        sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
        from nso import Nso
        cache[module]=Nso(str(private/'update'/module))
    nso=cache[module]
    base=MODULE_BASE[module]
    offset=address-base
    text_lo, text_len=nso.text
    if offset<text_lo or offset>text_lo+text_len-4 or offset%4:
        return ()
    count=min(2,(text_lo+text_len-offset)//4)
    return struct.unpack_from('<'+'I'*count,nso.image,offset)


def entry_kind(data, match):
    """Accept only the generator's first RET, or an exact NOP then RET.

    A function may contain unreachable code after that RET. That does not
    change the behavior of a direct call at the verified entry address.
    """
    addr=int(match.group(1),16)
    tail=data[match.end():match.end()+280]
    tail=re.sub(rb'^[ \t\r\n]*', b'', tail)
    label=b'L_'+format(addr,'x').encode()+b':;'
    if tail.startswith(label):
        tail=tail[len(label):].lstrip()
    if re.match(rb'^return;(?=[ \t\r\n}]|$)', tail):
        return 'RET'
    if tail.startswith(b'/* hint */'):
        tail=tail[len(b'/* hint */'):].lstrip()
        later=b'L_'+format(addr+4,'x').encode()+b':;'
        if tail.startswith(later):
            tail=tail[len(later):].lstrip()
        if re.match(rb'^return;(?=[ \t\r\n}]|$)', tail):
            return 'NOP_RET'
    return None


def locate_leaf(private, stats=None, read_original=None):
    """Scan ALL source chunks for verified table-linked, safe entry sequences.

    Ret-only candidates are preferred over NOP+RET. Every candidate also
    requires matching original NSO words; child independently re-verifies them.
    """
    stats = stats if stats is not None else {}
    stats.update(chunks_scanned=0, function_entries_seen=0, source_safe_shapes=0,
                 table_matched=0, original_opcode_matched=0, module_count=0)
    root=private/'MP4-02B-generated'/'update'/'first-run'
    cache={}
    original=read_original or (lambda module, addr: first_ops(private,module,addr,cache))
    fallback=None
    for module in MODULES:
        folder=root/module
        table=table_addresses(folder/(module+'_table.c'),module)
        stats['module_count']+=1
        chunks=sorted(folder.glob(module+'_[0-9][0-9][0-9].c'))
        if not chunks:
            raise LeafError('GENERATED_CHUNKS_MISSING')
        for file in chunks:
            if file.is_symlink() or not file.is_file():
                raise LeafError('GENERATED_FILE_INVALID')
            stats['chunks_scanned']+=1
            if file.stat().st_size == 0:
                continue
            with file.open('rb') as stream:
                with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
                    for match in ENTRY.finditer(data):
                        stats['function_entries_seen']+=1
                        kind=entry_kind(data,match)
                        if kind is None:
                            continue
                        stats['source_safe_shapes']+=1
                        addr=int(match.group(1),16)
                        if addr not in table:
                            continue
                        stats['table_matched']+=1
                        words=original(module,addr)
                        if kind=='RET' and len(words)>0 and words[0]==RET_OPCODE:
                            stats['original_opcode_matched']+=1
                            return module,addr,kind
                        if (kind=='NOP_RET' and len(words)>1 and
                                words[0]==NOP_OPCODE and words[1]==RET_OPCODE):
                            stats['original_opcode_matched']+=1
                            if fallback is None:
                                fallback=(module,addr,kind)
    if fallback is not None:
        return fallback
    raise LeafError('NO_VERIFIED_SAFE_ENTRY')

def parse_child(raw):
    if len(raw)>1024 or not raw.endswith('\n'):
        raise LeafError('CHILD_REPORT_INVALID')
    values={}
    keys={'result','code','native_error','translated_guest_calls','cpu_state_preserved'}
    for line in raw.splitlines():
        if line.count('=')!=1:
            raise LeafError('CHILD_REPORT_INVALID')
        key,value=line.split('=',1)
        if key in values or key not in keys:
            raise LeafError('CHILD_REPORT_INVALID')
        if key=='result':
            if value not in ('LEAF_RETURN_PASS','LEAF_RETURN_BLOCKED'):
                raise LeafError('CHILD_REPORT_INVALID')
        elif not re.fullmatch(r'\d{1,10}',value):
            raise LeafError('CHILD_REPORT_INVALID')
        values[key]=value
    if set(values)!=keys:
        raise LeafError('CHILD_REPORT_INVALID')
    if values['result']=='LEAF_RETURN_PASS' and not (values['code']=='0' and
        values['translated_guest_calls']=='1' and values['cpu_state_preserved']=='1'):
        raise LeafError('CHILD_REPORT_INCONSISTENT')
    return values


def public_report(result, status=None, module='none', stage='NOT_RUN', stats=None, kind='none', child_code=None):
    safe_results={'LEAF_EXECUTION_PASS_BOOT_BLOCKED','PRECHECK_BLOCKED','CHILD_FAILED','CHILD_TIMEOUT','REPORT_INVALID'}
    safe_stages={'NOT_RUN','LEAF_SELECTED','DLL_VERIFIED','CHILD_STARTED','CHILD_EXITED_ZERO','CHILD_EXITED_NONZERO','TIMEOUT'}
    if result not in safe_results: result='PRECHECK_BLOCKED'
    if stage not in safe_stages: stage='NOT_RUN'
    if module not in (*MODULES,'none'): module='none'
    status = status if status in {'none','PRIVATE_INPUT','GENERATION_INVALID','NO_SAFE_LEAF','DLL_ID_MISMATCH',
                'DLL_STATIC_INVALID','CHILD_START_FAILED','CHILD_NONZERO','CHILD_TIMEOUT',
                'CHILD_REPORT_INVALID','OUTPUT_EXISTS','WINDOWS_REQUIRED','INTERNAL_ERROR'} else 'INTERNAL_ERROR'
    stats=stats or {}
    counters=('chunks_scanned','function_entries_seen','source_safe_shapes',
              'table_matched','original_opcode_matched','module_count')
    fields=['scan=ALL_GENERATED_CHUNKS', 'selected_kind='+ (kind if kind in ('RET','NOP_RET') else 'none')]
    fields.extend(k+'='+str(int(stats.get(k,0))) for k in counters)
    if child_code is not None and isinstance(child_code,int) and 0<=child_code<=999:
        fields.append('child_status_code='+str(child_code))
    return '\n'.join([
        'MP4-03E isolated first translated guest-code execution: MP4-0.1.15',
        'version=update_1.1.0; execution=ONE_TRANSLATED_SAFE_LEAF; game_boot=none',
        'private_generated_C=LOCAL_ONLY; local_DLL=UNCHANGED; installed_preview=UNCHANGED_BY_PROBE',
        'leaf_source=VERIFIED_ENTRY_RET_OR_NOP_RET; original_mapped_opcodes=CHECKED_IN_CHILD',
        'selected_module='+module, 'child_process='+stage, *fields,
        'translated_guest_invocation='+('ONE_RETURNED_WITH_CPU_UNCHANGED' if result=='LEAF_EXECUTION_PASS_BOOT_BLOCKED' else 'NOT_VERIFIED'),
        'result='+result, 'error_category='+status,
        'boot_gate=BLOCKED_STG_1_FALLBACK_239_PROVISIONAL_BOOT_AND_UNVERIFIED_HLE_GPU',
        'LIMITATION: a bounded RET or NOP+RET native translated call is NOT startup, functional correctness, or a safe general-purpose guest entry.',
        'DO NOT UPLOAD: generated C, DLL, private child logs, selected address, game modules, keys or saves.'
    ])+'\n'


def run(private,source,preview,report,make):
    if sys.platform!='win32':
        return public_report('PRECHECK_BLOCKED','WINDOWS_REQUIRED'),False
    if report.exists() or report.is_symlink():
        return public_report('PRECHECK_BLOCKED','OUTPUT_EXISTS'),False
    scan_stats={}
    try:
        verify_input(private,source)
        _,generation_stats=validate_generation(private)
        if any(generation_stats[name]['chunks']<=0 for name in MODULES):
            raise LeafError('GENERATION_INVALID')
        module,address,kind=locate_leaf(private,scan_stats)
    except (LeafError, ProbeError, CompileError, ValueError, KeyError, OSError, UnicodeError) as exc:
        category='NO_SAFE_LEAF' if isinstance(exc,LeafError) and ('ENTRY' in str(exc) or 'LEAF' in str(exc)) else 'GENERATION_INVALID'
        return public_report('PRECHECK_BLOCKED',category,stats=scan_stats),False
    out=private/'MP4-03B-abi'/'update'
    dll=out/'lasgame-mp4-03b.dll'
    try:
        safe_file(dll)
        expected=full_library_id(private,source,out,make)
        sidecar=safe_file(Path(str(dll)+'.id')).read_text(encoding='ascii').strip()
        if sidecar!=expected:
            return public_report('PRECHECK_BLOCKED','DLL_ID_MISMATCH',module,'LEAF_SELECTED',scan_stats,kind),False
        static=inspect_dll(dll,expected)
        if not all(static[k] for k in ('export','host_import','embedded_id')):
            return public_report('PRECHECK_BLOCKED','DLL_STATIC_INVALID',module,'LEAF_SELECTED',scan_stats,kind),False
    except (ProbeError, CompileError, AbiError, OSError,KeyError,ValueError,UnicodeError):
        return public_report('PRECHECK_BLOCKED','DLL_STATIC_INVALID',module,'LEAF_SELECTED',scan_stats,kind),False
    work=private/'MP4-03E-exec'/'reset-0.1.15'/'update'
    if work.is_symlink() or work.parent.is_symlink() or work.parent.parent.is_symlink():
        return public_report('PRECHECK_BLOCKED','PRIVATE_INPUT',module,'DLL_VERIFIED',scan_stats,kind),False
    work.mkdir(parents=True,exist_ok=True)
    child=work/'child.private.txt'
    log=work/'child.private.log'
    if child.exists() or child.is_symlink() or log.exists() or log.is_symlink():
        return public_report('PRECHECK_BLOCKED','OUTPUT_EXISTS',module,'DLL_VERIFIED',scan_stats,kind),False
    # MP4-ID1 note: historical diagnostic - the pre-ID1 preview\MP4ReCOMP\lasrecomp.exe install it was written for;
    # kept as it was (the current flow is Prepare, mp4_prepare.py, with mp4recomp.exe: mp4_host.py).
    exe=safe_file(preview/'MP4ReCOMP'/'lasrecomp.exe')
    env=os.environ.copy()
    for name in ('MP4_03C_PROBE_CHILD','MP4_03D_MAP_CHILD','LARECOMP_GAME_LIB','LARECOMP_REEXEC_FORCE','LARECOMP_INPUT'):
        env.pop(name,None)
    env['MP4_03E_LEAF_CHILD']='1'
    with log.open('wb') as stream:
        try:
            proc=subprocess.run([str(exe),'--mp4-leaf-child',str(private/'update'),
                       str(dll),module,format(address,'x'),kind,str(child)],
                       env=env,cwd=str(preview/'MP4ReCOMP'),stdout=stream,
                       stderr=subprocess.STDOUT,timeout=25,
                       creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),check=False)
        except subprocess.TimeoutExpired:
            return public_report('CHILD_TIMEOUT','CHILD_TIMEOUT',module,'TIMEOUT',scan_stats,kind),False
        except OSError:
            return public_report('CHILD_FAILED','CHILD_START_FAILED',module,'CHILD_STARTED',scan_stats,kind),False
    if proc.returncode != 0:
        try:
            code=int(parse_child(safe_file(child).read_text(encoding='ascii'))['code'])
        except (OSError,UnicodeError,LeafError,ValueError):
            code=None
        return public_report('CHILD_FAILED','CHILD_NONZERO',module,'CHILD_EXITED_NONZERO',scan_stats,kind,code),False
    try:
        if child.is_symlink():
            raise LeafError('CHILD_REPORT_INVALID')
        parsed=parse_child(safe_file(child).read_text(encoding='ascii'))
    except (OSError,UnicodeError,LeafError):
        return public_report('REPORT_INVALID','CHILD_REPORT_INVALID',module,'CHILD_EXITED_ZERO',scan_stats,kind),False
    if parsed['result'] != 'LEAF_RETURN_PASS':
        return public_report('CHILD_FAILED','CHILD_NONZERO',module,'CHILD_EXITED_ZERO',stats,kind,int(parsed['code'])),False
    return public_report('LEAF_EXECUTION_PASS_BOOT_BLOCKED','none',module,'CHILD_EXITED_ZERO',scan_stats,kind,0),True


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('private',type=Path)
    parser.add_argument('--source',type=Path,required=True)
    parser.add_argument('--preview',type=Path,required=True)
    parser.add_argument('--make',type=Path,required=True)
    parser.add_argument('--report',type=Path,required=True)
    a=parser.parse_args()
    if a.report.exists() or a.report.is_symlink():
        print('Previous report exists; do not overwrite.')
        return 1
    try:
        result,ok=run(a.private.resolve(),a.source.resolve(),a.preview.resolve(),a.report,a.make)
    except Exception:
        result,ok=public_report('PRECHECK_BLOCKED','INTERNAL_ERROR'),False
    a.report.parent.mkdir(parents=True,exist_ok=True)
    a.report.write_text(result,encoding='utf-8')
    print(result)
    return 0 if ok else 1

if __name__=='__main__':
    raise SystemExit(main())
