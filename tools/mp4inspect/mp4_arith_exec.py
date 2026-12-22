#!/usr/bin/env python3
"""03F: local, bounded translated arithmetic execution. Never boots a game.

Search generated entry functions for an exact register-only AArch64 instruction
followed by RET (optionally NOP-prefixed). Verify the local original words,
translation source and generated function table before an isolated native call.
"""
import argparse
import mmap
import os
from pathlib import Path
import re
import subprocess
import sys
import struct

from mp4_leaf_exec import ENTRY, MODULES, MODULE_BASE, table_addresses, parse_child, LeafError
from mp4_native_compile import validate_generation, CompileError
from mp4_runtime_probe import verify_input, safe_file, ProbeError
from mp4_native_abi import full_library_id, inspect_dll, AbiError

# Intentionally fixed seed, independently checked in the native child.
SEED_X0 = 0x123456789ABCDEF0
SEED_X1 = 0x0FEDCBA987654321
RET = 0xD65F03C0
NOP = 0xD503201F
ALLOWED = ('ADD64','SUB64','ADD32','SUB32','MOVZ64','MOVN64','MOVZ32','MOVN32','MOVX1','MOVW1')

class ArithError(Exception):
    pass


def decode_op(w):
    """Independent ARMv8 integer decode; no memory, branch or flags allowed."""
    imm12 = (w >> 10) & 0xfff
    for base, kind, bits in ((0x91000000,'ADD64',64),(0xD1000000,'SUB64',64),
                              (0x11000000,'ADD32',32),(0x51000000,'SUB32',32)):
        if (w & 0xFFC003FF) == base and imm12:
            mask=(1<<bits)-1
            a=SEED_X0 & mask
            result=(a + imm12 if kind.startswith('ADD') else a - imm12) & mask
            if result != SEED_X0: return kind,result
    for base, kind, bits in ((0xD2800000,'MOVZ64',64),(0x92800000,'MOVN64',64),
                              (0x52800000,'MOVZ32',32),(0x12800000,'MOVN32',32)):
        if (w & 0xFF80001F) == base:
            hw=(w >> 21) & 3
            if bits==32 and hw>1: continue
            imm=((w>>5)&0xffff) << (16*hw)
            result=imm if kind.startswith('MOVZ') else ~imm & ((1<<bits)-1)
            if result != SEED_X0: return kind,result
    if w==0xAA0103E0: return 'MOVX1',SEED_X1
    if w==0x2A0103E0: return 'MOVW1',SEED_X1 & 0xffffffff
    return None


def read_words(private,module,address,cache):
    if module not in cache:
        sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
        from nso import Nso
        cache[module]=Nso(str(private/'update'/module))
    nso=cache[module]
    off=address-MODULE_BASE[module]
    low,length=nso.text
    if off < low or off%4 or off > low + length - 8:
        return ()
    count=min(3,(low+length-off)//4)
    return struct.unpack_from('<'+'I'*count,nso.image,off)


def classify_words(words):
    if len(words)<2: return None
    skip=1 if words[0]==NOP else 0
    if len(words)<skip+2 or words[skip+1]!=RET: return None
    decoded=decode_op(words[skip])
    if not decoded: return None
    kind, expected=decoded
    return kind,expected,skip


def skip_label(data, address):
    data=data.lstrip()
    label=(f'L_{address:x}:;').encode('ascii')
    if data.startswith(label): data=data[len(label):].lstrip()
    return data


def generated_shape_matches(data, match, words):
    """Match exact first emitted C operation(s), not a substring further inside a function."""
    found=classify_words(words)
    if not found: return None
    kind,expected,skip=found
    addr=int(match.group(1),16)
    tail=skip_label(data[match.end():match.end()+600],addr)
    if skip:
        if not tail.startswith(b'/* hint */'): return None
        tail=skip_label(tail[len(b'/* hint */'):],addr+4)
    try:
        # Compare the generator's own expected C for this single instruction.
        tools_dir=str(Path(__file__).resolve().parents[1])
        if tools_dir not in sys.path: sys.path.insert(0,tools_dir)
        from lifter import Lifter
        lifter=Lifter(0,simd='c')
        op=lifter.lift(words[skip],addr+skip*4)
        if op.kind!='op': return None
        emitted=op.code.encode('ascii')
    except Exception:
        # Deliberately reject any lifter failure without printing private opcodes.
        return None
    if not tail.startswith(emitted): return None
    tail=skip_label(tail[len(emitted):],addr+(skip+1)*4)
    if not re.match(rb'^return;(?=[ \t\r\n}]|$)',tail): return None
    return kind,expected,skip


def locate(private, stats=None, reader=None):
    stats=stats if stats is not None else {}
    stats.update(chunks_scanned=0,entries_scanned=0,op_ret_shapes=0,source_matched=0,
                 table_matched=0,original_verified=0,module_count=0)
    generated=private/'MP4-02B-generated'/'update'/'first-run'
    cache={}
    get=reader or (lambda m,a: read_words(private,m,a,cache))
    # Arithmetic gets priority: do not stop at MOVZ if a real ADD/SUB exists.
    fallback=None
    for module in MODULES:
        table=table_addresses(generated/module/(module+'_table.c'),module)
        stats['module_count']+=1
        chunks=sorted((generated/module).glob(module+'_[0-9][0-9][0-9].c'))
        if not chunks: raise ArithError('GENERATED_CHUNKS_MISSING')
        for file in chunks:
            if file.is_symlink() or not file.is_file(): raise ArithError('GENERATED_FILE_INVALID')
            stats['chunks_scanned']+=1
            if file.stat().st_size==0: continue
            with file.open('rb') as f:
                with mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as data:
                    for match in ENTRY.finditer(data):
                        stats['entries_scanned']+=1
                        addr=int(match.group(1),16)
                        if addr not in table: continue
                        stats['table_matched']+=1
                        words=get(module,addr)
                        desc=classify_words(words)
                        if desc is None: continue
                        stats['op_ret_shapes']+=1
                        shape=generated_shape_matches(data,match,words)
                        if shape is None or shape!=desc: continue
                        stats['source_matched']+=1
                        stats['original_verified']+=1
                        kind,expected,skip=shape
                        if kind.startswith(('ADD','SUB')):
                            return module,addr,kind,expected,skip
                        if fallback is None:
                            fallback=(module,addr,kind,expected,skip)
    if fallback: return fallback
    raise ArithError('NO_VERIFIED_ARITHMETIC_ENTRY')


def parse_arith_child(raw):
    if len(raw)>1024 or not raw.endswith('\n'): raise ArithError('CHILD_REPORT_INVALID')
    fields={}
    expected={'result','code','native_error','translated_guest_calls','cpu_expected_matched','x0_changed'}
    for line in raw.splitlines():
        if line.count('=')!=1: raise ArithError('CHILD_REPORT_INVALID')
        k,v=line.split('=',1)
        if k not in expected or k in fields: raise ArithError('CHILD_REPORT_INVALID')
        if k=='result':
            if v not in ('ARITH_PASS','ARITH_BLOCKED'): raise ArithError('CHILD_REPORT_INVALID')
        elif not re.fullmatch(r'[0-9]{1,10}',v): raise ArithError('CHILD_REPORT_INVALID')
        fields[k]=v
    if set(fields)!=expected: raise ArithError('CHILD_REPORT_INVALID')
    if fields['result']=='ARITH_PASS' and any(fields[k]!='1' for k in
                ('translated_guest_calls','cpu_expected_matched','x0_changed')): raise ArithError('CHILD_REPORT_INVALID')
    if fields['result']=='ARITH_PASS' and fields['code']!='0': raise ArithError('CHILD_REPORT_INVALID')
    return fields


def public_report(result,category='none',module='none',kind='none',stats=None,child='NOT_RUN',instructions=0):
    results={'ARITH_EXECUTION_PASS_BOOT_BLOCKED','PRECHECK_BLOCKED','CHILD_FAILED','CHILD_TIMEOUT','REPORT_INVALID'}
    categories={'none','PRIVATE_INPUT','GENERATION_INVALID','NO_ARITH_ENTRY','DLL_ID_MISMATCH',
                'DLL_STATIC_INVALID','OUTPUT_EXISTS','CHILD_START_FAILED','CHILD_NONZERO',
                'CHILD_TIMEOUT','CHILD_REPORT_INVALID','WINDOWS_REQUIRED','INTERNAL_ERROR'}
    if result not in results: result='PRECHECK_BLOCKED'
    if category not in categories:category='INTERNAL_ERROR'
    if module not in (*MODULES,'none'):module='none'
    if kind not in (*ALLOWED,'none'):kind='none'
    if child not in {'NOT_RUN','CHILD_EXITED_ZERO','CHILD_EXITED_NONZERO','TIMEOUT','START_FAILED'}:child='NOT_RUN'
    fields=[f'{x}={int((stats or {}).get(x,0))}' for x in
            ('chunks_scanned','entries_scanned','op_ret_shapes','source_matched',
             'table_matched','original_verified','module_count')]
    return '\n'.join([
        'MP4-03F verified translated arithmetic execution: MP4-0.1.16',
        'version=update_1.1.0; execution=ONE_REGISTER_OPERATION_AND_RET; game_boot=none',
        'private_game_material=LOCAL_ONLY; installed_preview=UNCHANGED_BY_PROBE',
        'selected_module='+module,'arithmetic_kind='+kind,
        'child_process='+child,'guest_instructions_verified='+str(instructions),*fields,
        'translated_guest_invocation='+('ONE_RETURNED_WITH_EXPECTED_REGISTER_RESULT' if result=='ARITH_EXECUTION_PASS_BOOT_BLOCKED' else 'NOT_VERIFIED'),
        'result='+result,'error_category='+category,
        'boot_gate=BLOCKED_STG_1_FALLBACK_239_PROVISIONAL_BOOT_AND_UNVERIFIED_HLE_GPU',
        'LIMITATION: register arithmetic is NOT initialization, boot, graphics, or broad gameplay correctness.',
        'DO NOT UPLOAD: generated C, DLL, private child logs, selected address, game modules, keys, or saves.'
    ])+'\n'


def run(private,source,preview,report,make):
    if sys.platform!='win32':return public_report('PRECHECK_BLOCKED','WINDOWS_REQUIRED'),False
    if report.exists() or report.is_symlink():return public_report('PRECHECK_BLOCKED','OUTPUT_EXISTS'),False
    stats={}
    try:
        verify_input(private,source)
        _,generation_stats=validate_generation(private)
        if any(generation_stats[name]['chunks']<=0 for name in MODULES):raise ArithError('GENERATION_INVALID')
        module,addr,kind,expected,skip=locate(private,stats)
    except (ArithError, LeafError, ProbeError, CompileError,ValueError,KeyError,OSError,UnicodeError) as exc:
        category='NO_ARITH_ENTRY' if isinstance(exc,ArithError) and 'ARITHMETIC_ENTRY' in str(exc) else 'GENERATION_INVALID'
        return public_report('PRECHECK_BLOCKED',category,stats=stats),False
    out=private/'MP4-03B-abi'/'update'
    dll=out/'lasgame-mp4-03b.dll'
    try:
        safe_file(dll)
        expected_id=full_library_id(private,source,out,make)
        sidecar=safe_file(Path(str(dll)+'.id')).read_text(encoding='ascii').strip()
        if sidecar!=expected_id:return public_report('PRECHECK_BLOCKED','DLL_ID_MISMATCH',module,kind,stats),False
        info=inspect_dll(dll,expected_id)
        if not all(info[k] for k in ('export','host_import','embedded_id')):
            return public_report('PRECHECK_BLOCKED','DLL_STATIC_INVALID',module,kind,stats),False
    except (ProbeError,CompileError,AbiError,OSError,KeyError,ValueError,UnicodeError):
        return public_report('PRECHECK_BLOCKED','DLL_STATIC_INVALID',module,kind,stats),False
    work=private/'MP4-03F-exec'/'update'
    if any(x.is_symlink() for x in (work,work.parent)):
        return public_report('PRECHECK_BLOCKED','PRIVATE_INPUT',module,kind,stats),False
    work.mkdir(parents=True,exist_ok=True)
    child=work/'child.private.txt'
    log=work/'child.private.log'
    if any(x.exists() or x.is_symlink() for x in (child,log)):
        return public_report('PRECHECK_BLOCKED','OUTPUT_EXISTS',module,kind,stats),False
    # MP4-ID1 note: historical diagnostic - the pre-ID1 preview\MP4ReCOMP\lasrecomp.exe install it was written for;
    # kept as it was (the current flow is Prepare, mp4_prepare.py, with mp4recomp.exe: mp4_host.py).
    exe=safe_file(preview/'MP4ReCOMP'/'lasrecomp.exe')
    env=os.environ.copy()
    for name in ('MP4_03C_PROBE_CHILD','MP4_03D_MAP_CHILD','MP4_03E_LEAF_CHILD',
                 'LARECOMP_GAME_LIB','LARECOMP_REEXEC_FORCE','LARECOMP_INPUT'):
        env.pop(name,None)
    env['MP4_03F_ARITH_CHILD']='1'
    with log.open('wb') as stream:
        try:
            proc=subprocess.run([str(exe),'--mp4-arith-child',str(private/'update'),str(dll),
                 module,format(addr,'x'),kind,str(child)],env=env,cwd=str(preview/'MP4ReCOMP'),
                 stdout=stream,stderr=subprocess.STDOUT,timeout=25,
                 creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),check=False)
        except subprocess.TimeoutExpired:
            return public_report('CHILD_TIMEOUT','CHILD_TIMEOUT',module,kind,stats,'TIMEOUT',2+skip),False
        except OSError:
            return public_report('CHILD_FAILED','CHILD_START_FAILED',module,kind,stats,'START_FAILED',2+skip),False
    if proc.returncode!=0:
        return public_report('CHILD_FAILED','CHILD_NONZERO',module,kind,stats,'CHILD_EXITED_NONZERO',2+skip),False
    try:
        parsed=parse_arith_child(safe_file(child).read_text(encoding='ascii'))
    except (OSError,UnicodeError,ArithError):
        return public_report('REPORT_INVALID','CHILD_REPORT_INVALID',module,kind,stats,'CHILD_EXITED_ZERO',2+skip),False
    if parsed['result']!='ARITH_PASS':
        return public_report('CHILD_FAILED','CHILD_NONZERO',module,kind,stats,'CHILD_EXITED_ZERO',2+skip),False
    return public_report('ARITH_EXECUTION_PASS_BOOT_BLOCKED','none',module,kind,stats,'CHILD_EXITED_ZERO',2+skip),True


def main():
    p=argparse.ArgumentParser()
    p.add_argument('private',type=Path)
    p.add_argument('--source',type=Path,required=True)
    p.add_argument('--preview',type=Path,required=True)
    p.add_argument('--make',type=Path,required=True)
    p.add_argument('--report',type=Path,required=True)
    a=p.parse_args()
    if a.report.exists() or a.report.is_symlink():
        print('Existing report; preserve it before retrying.')
        return 1
    try:result,passed=run(a.private.resolve(),a.source.resolve(),a.preview.resolve(),a.report,a.make)
    except Exception:
        result,passed=public_report('PRECHECK_BLOCKED','INTERNAL_ERROR'),False
    a.report.parent.mkdir(parents=True,exist_ok=True)
    a.report.write_text(result,encoding='utf-8')
    print(result)
    return 0 if passed else 1

if __name__=='__main__':raise SystemExit(main())
