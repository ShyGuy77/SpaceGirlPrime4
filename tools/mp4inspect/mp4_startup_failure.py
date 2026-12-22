#!/usr/bin/env python3
"""MP4-04B: classify an isolated startup failure; never export private game bytes.

The native runtime and private logs remain entirely on the user's computer.
This produces only stage names, a Windows exit code, and allowlisted categories.
"""
import argparse
import os
import re
from pathlib import Path
import subprocess
import sys
import time

from mp4_init_start import validate

VERSION='MP4-0.1.18'
BASE=('VERSION_VERIFIED','MODULES_MAPPED','LIBRARY_BOUND','KERNEL_DISPATCH_READY',
      'INIT_ENTRY_RESOLVED','MAIN_THREAD_CREATED')
GUEST=('GUEST_ENTRY_DISPATCH_RESOLVED','ENTRY_NATIVE_CALL_BOUNDARY',
       'SUBSEQUENT_DISPATCH_OBSERVED','HLE_DISPATCH_OBSERVED')
TERMINAL=('INIT_SYMBOL_MISSING','INIT_FUNCTION_NOT_TRANSLATED')
STAGES=BASE+GUEST+('MAIN_THREAD_STARTED','OBSERVATION_WINDOW_COMPLETE')+TERMINAL
EXIT_CATEGORIES={
    0xC0000005:'WINDOWS_ACCESS_VIOLATION',
    0xC000001D:'WINDOWS_ILLEGAL_INSTRUCTION',
    0xC00000FD:'WINDOWS_STACK_OVERFLOW',
    0x80000003:'WINDOWS_BREAKPOINT',
    0xC0000409:'WINDOWS_FAIL_FAST',
    0xC0000135:'WINDOWS_DLL_NOT_FOUND',
    0xC0000142:'WINDOWS_DLL_INITIALIZATION_FAILED',
    0xC0000374:'WINDOWS_HEAP_CORRUPTION',
    3:'RUNTIME_ABORT_FATAL_OR_CRASH_REPORT',  # MP4-04F: abort() after FATAL / crash report (see private log)
}
LOG_HINTS=(
    (b'no function at ', 'TRANSLATED_TARGET_MISSING'),
    (b'undefined instruction / trap', 'GUEST_TRAP_REPORTED'),
    (b'*** read accessing', 'MEMORY_READ_FAULT_REPORTED'),
    (b'*** write accessing', 'MEMORY_WRITE_FAULT_REPORTED'),
    # MP4-04F: the Windows crash filter reports "*** exception <code> accessing <addr>" (platform/windows.c),
    # never "read"/"write" accessing - those are the Linux/macOS strings, so Windows faults went unrecognized.
    (b'*** exception c0000005 accessing', 'HOST_ACCESS_VIOLATION_REPORTED'),
    (b'*** exception c00000fd accessing', 'HOST_STACK_OVERFLOW_REPORTED'),
    (b'*** exception ', 'HOST_EXCEPTION_REPORTED'),
    (b'assertion failed', 'ASSERTION_REPORTED'),
    (b'[hle] unimplemented', 'UNIMPLEMENTED_HLE_OBSERVED'),
    (b'fatal: unimplemented svc ', 'UNIMPLEMENTED_SWITCH_SVC'),
    (b'fatal: svcbreak', 'GUEST_BREAK_ASSERTION'),
    (b'fatal: guest symbol ', 'GUEST_SYMBOL_MISSING'),
    (b'fatal: could not create a game thread', 'HOST_THREAD_CREATE_FAILED'),
    (b'fatal: no function at ', 'TRANSLATED_TARGET_MISSING'),
    (b'fatal: hle heap exhausted', 'HLE_MEMORY_EXHAUSTED'),
    (b'fatal: ', 'HOST_RUNTIME_FATAL_OTHER'),
)

class ReportError(Exception): pass


def parse_progress(raw):
    """Strictly validate stage-only records; accept a truncated last line on crash."""
    if len(raw)>4096: raise ReportError('PROGRESS_INVALID')
    partial=bool(raw and not raw.endswith('\n'))
    lines=raw.split('\n')
    if partial: lines=lines[:-1]
    else: lines=lines[:-1] if lines and lines[-1]=='' else lines
    stages=[]
    for line in lines:
        if not line.startswith('stage=') or line[6:] not in STAGES:
            raise ReportError('PROGRESS_INVALID')
        stage=line[6:]
        if stage in stages: raise ReportError('PROGRESS_INVALID')
        stages.append(stage)
    if not stages or stages[0]!='VERSION_VERIFIED': raise ReportError('PROGRESS_INVALID')
    prefix=0
    for idx,stage in enumerate(stages):
        if stage in BASE:
            if prefix>=len(BASE) or BASE[prefix]!=stage: raise ReportError('PROGRESS_INVALID')
            prefix+=1
        elif stage in TERMINAL:
            if prefix!=4 or idx!=len(stages)-1: raise ReportError('PROGRESS_INVALID')
        elif stage in GUEST:
            if prefix<6: raise ReportError('PROGRESS_INVALID')
            if stage!='GUEST_ENTRY_DISPATCH_RESOLVED' and 'GUEST_ENTRY_DISPATCH_RESOLVED' not in stages[:idx]:
                raise ReportError('PROGRESS_INVALID')
        elif stage=='MAIN_THREAD_STARTED':
            if prefix!=6: raise ReportError('PROGRESS_INVALID')
        elif stage=='OBSERVATION_WINDOW_COMPLETE':
            if 'MAIN_THREAD_STARTED' not in stages[:idx] or idx!=len(stages)-1:
                raise ReportError('PROGRESS_INVALID')
    return stages,partial


def windows_exit(code,timed_out=False):
    if timed_out: return 'NOT_AVAILABLE','WATCHDOG_TIMEOUT'
    if code is None: return 'NOT_AVAILABLE','CHILD_NOT_STARTED'
    n=code & 0xffffffff
    if n==0: category='EXIT_ZERO'
    elif n in EXIT_CATEGORIES: category=EXIT_CATEGORIES[n]
    elif n < 128: category='PROCESS_EXIT_NONZERO'
    else: category='WINDOWS_EXCEPTION_OR_PROCESS_EXIT_OTHER'
    return f'0x{n:08X}',category


def log_hint(path):
    """Never echo any private log content, even a small excerpt."""
    try:
        if path.is_symlink(): return 'LOG_UNAVAILABLE'
        with path.open('rb') as f:
            f.seek(0,2)
            n=f.tell()
            f.seek(max(0,n-262144))
            data=f.read(262144).lower()
    except (OSError,ValueError): return 'LOG_UNAVAILABLE'
    for pattern,label in LOG_HINTS:
        if pattern in data:return label
    return 'NONE_RECOGNIZED'


def last_hle_symbol(path):
    """Only export recognizable SDK symbol names, never arbitrary private log text."""
    try:
        if path.is_symlink(): return 'NONE_RECORDED'
        with path.open('rb') as f:
            f.seek(0, 2)
            f.seek(max(0, f.tell() - 262144))
            raw = f.read(262144)
    except OSError:
        return 'NONE_RECORDED'
    found = re.findall(rb'(?m)^\[mp4-04e\] hle_symbol=([^\r\n]{1,140})$', raw)
    for value in reversed(found):
        try: name = value.decode('ascii')
        except UnicodeDecodeError: continue
        if name in ('<rtld_init_sdk>', '<rtld_init_main>', '<rtld_fini>'):
            return name
        if re.fullmatch(r'(?:_ZN2nn|_ZNSt3__|nvn)[A-Za-z0-9_]{1,120}', name):
            return name
    return 'NONE_RECORDED'

def safe_result(*,state='PRECHECK_BLOCKED',stages=(),partial=False,process='NOT_RUN',
                exit_hex='NOT_AVAILABLE',exit_category='CHILD_NOT_STARTED',hint='LOG_UNAVAILABLE',
                hle_symbol='NONE_RECORDED'):
    valid_states={'PRECHECK_BLOCKED','STARTUP_FAILURE_CAPTURED','STARTUP_TIMEOUT_CAPTURED',
                  'STARTUP_CHILD_EXITED_ZERO','STARTUP_PROGRESS_INVALID','STARTUP_NOT_REACHED'}
    valid_processes={'NOT_RUN','EXITED_ZERO','EXITED_NONZERO','TIMEOUT','START_FAILED'}
    valid_exits={'NOT_AVAILABLE'} | {f'0x{x:08X}' for x in [0]}
    if state not in valid_states:state='PRECHECK_BLOCKED'
    if process not in valid_processes:process='NOT_RUN'
    if exit_hex!='NOT_AVAILABLE' and not (len(exit_hex)==10 and exit_hex.startswith('0x') and
                                         all(c in '0123456789ABCDEF' for c in exit_hex[2:])):
        exit_hex='NOT_AVAILABLE'
    categories=set(EXIT_CATEGORIES.values())|{
        'EXIT_ZERO','WATCHDOG_TIMEOUT','CHILD_NOT_STARTED','PROCESS_EXIT_NONZERO',
        'WINDOWS_EXCEPTION_OR_PROCESS_EXIT_OTHER'}
    if exit_category not in categories:exit_category='CHILD_NOT_STARTED'
    hints={label for _,label in LOG_HINTS}|{'NONE_RECOGNIZED','LOG_UNAVAILABLE'}
    if hint not in hints:hint='LOG_UNAVAILABLE'
    if hle_symbol not in ('<rtld_init_sdk>','<rtld_init_main>','<rtld_fini>','NONE_RECORDED') and not re.fullmatch(
            r'(?:_ZN2nn|_ZNSt3__|nvn)[A-Za-z0-9_]{1,120}', hle_symbol):
        hle_symbol='NONE_RECORDED'
    stages=tuple(s for s in stages if s in STAGES)
    return '\n'.join([
        f'MP4-04B isolated initialization failure classification: {VERSION}',
        'version=update_1.1.0; target=nn::init::Start; normal_play=DISABLED',
        'private_game_material=LOCAL_ONLY; guest_boot=NOT_PROVEN',
        'child_process='+process,
        'child_exit_code_hex='+exit_hex,
        'child_exit_category='+exit_category,
        'last_verified_stage='+(stages[-1] if stages else 'NOT_STARTED'),
        'entry_dispatch_observed='+('YES' if 'GUEST_ENTRY_DISPATCH_RESOLVED' in stages else 'NO'),
        'native_entry_call_boundary='+('YES' if 'ENTRY_NATIVE_CALL_BOUNDARY' in stages else 'NO'),
        'subsequent_dispatch_observed='+('YES' if 'SUBSEQUENT_DISPATCH_OBSERVED' in stages else 'NO'),
        'hle_dispatch_observed='+('YES' if 'HLE_DISPATCH_OBSERVED' in stages else 'NO'),
        'progress_partial='+('YES' if partial else 'NO'),
        'private_log_hint='+hint,
        'last_hle_symbol='+hle_symbol,
        'result='+state,
        'known_translation_blockers=STG:1; branch_fallback_events:239',
        'LIMITATION: reaching a dispatch boundary does not prove guest instructions completed or game booted.',
        'DO NOT UPLOAD: local-private, logs, game DLL, ExeFS, keys, saves, generated C, memory dumps.',
    ])+'\n'


def run(private,source,preview,make,report):
    if report.is_symlink() or report.exists(): return safe_result(),False
    try:
        exe,exefs,dll=validate(private,source,preview,make)
    except Exception:
        return safe_result(),False
    parent=private/'MP4-04B-startup'/'update'
    if parent.is_symlink():return safe_result(),False
    run_dir=parent/(time.strftime('%Y%m%dT%H%M%SZ',time.gmtime())+'-'+str(os.getpid()))
    if run_dir.is_symlink() or run_dir.exists():return safe_result(),False
    run_dir.mkdir(parents=True,exist_ok=False)
    sandbox=run_dir/'sandbox'
    sandbox.mkdir()
    romfs=sandbox/'romfs'
    romfs.mkdir()
    progress=run_dir/'progress.private.txt'
    log=run_dir/'runtime.private.log'
    env=os.environ.copy()
    for name in ('MP4_03C_PROBE_CHILD','MP4_03D_MAP_CHILD','MP4_03E_LEAF_CHILD',
                 'MP4_03F_ARITH_CHILD','LARECOMP_GAME_LIB','LARECOMP_INPUT',
                 'LARECOMP_REEXEC_FORCE','LARECOMP_FORCE_LAUNCHER',
                 'LARECOMP_WAIT_DUMP','LARECOMP_HANG_DUMP'):
        env.pop(name,None)
    env['MP4_04A_INIT_CHILD']='1'  # existing verified child-only gate
    env['LARECOMP_NO_LAUNCHER']='1'
    env['LARECOMP_HANG_DUMP']='0'
    rc=None;timed_out=False
    with log.open('wb') as f:
        try:
            p=subprocess.run([str(exe),'--mp4-init-child',str(exefs),str(dll),str(progress),str(romfs)],
                env=env,cwd=str(sandbox),stdout=f,stderr=subprocess.STDOUT,timeout=15,
                creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),check=False)
            rc=p.returncode
        except subprocess.TimeoutExpired:timed_out=True
        except OSError:
            return safe_result(process='START_FAILED'),False
    process='TIMEOUT' if timed_out else ('EXITED_ZERO' if rc==0 else 'EXITED_NONZERO')
    hexcode,cat=windows_exit(rc,timed_out)
    hint=log_hint(log)
    hle_symbol=last_hle_symbol(log)
    stages=();partial=False
    if progress.is_file() and not progress.is_symlink():
        try:
            stages,partial=parse_progress(progress.read_text(encoding='ascii'))
        except (UnicodeError,OSError,ReportError):
            return safe_result(state='STARTUP_PROGRESS_INVALID',process=process,
                 exit_hex=hexcode,exit_category=cat,hint=hint,hle_symbol=hle_symbol),False
    if timed_out:state='STARTUP_TIMEOUT_CAPTURED'
    elif rc not in (None,0):state='STARTUP_FAILURE_CAPTURED'
    elif stages:state='STARTUP_CHILD_EXITED_ZERO'
    else:state='STARTUP_NOT_REACHED'
    return safe_result(state=state,stages=stages,partial=partial,process=process,
                       exit_hex=hexcode,exit_category=cat,hint=hint,hle_symbol=hle_symbol),True


def main():
    p=argparse.ArgumentParser()
    p.add_argument('private',type=Path)
    p.add_argument('--source',type=Path,required=True)
    p.add_argument('--preview',type=Path,required=True)
    p.add_argument('--make',type=Path,required=True)
    p.add_argument('--report',type=Path,required=True)
    a=p.parse_args()
    if a.report.is_symlink() or a.report.exists():
        print('04B result already exists; do not overwrite it.')
        return 1
    try:
        result,ran=run(a.private.resolve(),a.source.resolve(),a.preview.resolve(),a.make,a.report)
    except Exception:
        result,ran=safe_result(),False
    a.report.parent.mkdir(parents=True,exist_ok=True)
    a.report.write_text(result,encoding='utf-8')
    print(result)
    return 0 if ran else 1

if __name__=='__main__':raise SystemExit(main())
