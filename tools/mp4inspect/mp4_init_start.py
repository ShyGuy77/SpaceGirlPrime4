#!/usr/bin/env python3
"""MP4-04A: supervised first initialization-entry attempt, NOT a game boot.

All NSOs, DLLs, CPU traces, host logs and addresses stay in local-private.
The exported report consists only of validated categories and stage names.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from mp4_native_abi import full_library_id, inspect_dll
from mp4_runtime_probe import safe_file, verify_input

STAGES = (
    'VERSION_VERIFIED', 'MODULES_MAPPED', 'LIBRARY_BOUND',
    'KERNEL_DISPATCH_READY', 'INIT_SYMBOL_MISSING',
    'INIT_FUNCTION_NOT_TRANSLATED', 'INIT_ENTRY_RESOLVED',
    'MAIN_THREAD_CREATED', 'MAIN_THREAD_STARTED',
    'GUEST_ENTRY_DISPATCH_RESOLVED', 'OBSERVATION_WINDOW_COMPLETE',
)
class InitError(Exception):
    pass


def parse_stages(raw):
    """Strict parser: never echo private child paths or trace output."""
    if len(raw) > 3072 or not raw.endswith('\n'):
        raise InitError('PROGRESS_FORMAT_INVALID')
    stages = []
    for line in raw.splitlines():
        if not line.startswith('stage=') or line[6:] not in STAGES:
            raise InitError('PROGRESS_FORMAT_INVALID')
        if line[6:] in stages:
            raise InitError('PROGRESS_DUPLICATE_STAGE')
        stages.append(line[6:])
    if not stages or stages[0] != 'VERSION_VERIFIED':
        raise InitError('PROGRESS_SEQUENCE_INVALID')
    prefix = ['VERSION_VERIFIED','MODULES_MAPPED','LIBRARY_BOUND',
              'KERNEL_DISPATCH_READY','INIT_ENTRY_RESOLVED','MAIN_THREAD_CREATED']
    progress = 0
    created = False
    started = False
    for i, stage in enumerate(stages):
        if stage in ('INIT_SYMBOL_MISSING','INIT_FUNCTION_NOT_TRANSLATED'):
            if progress != 4 or stage != stages[-1]:
                raise InitError('PROGRESS_SEQUENCE_INVALID')
            continue
        if stage in prefix:
            if stage != prefix[progress]:
                raise InitError('PROGRESS_SEQUENCE_INVALID')
            progress += 1
            if stage == 'MAIN_THREAD_CREATED': created = True
        elif stage == 'MAIN_THREAD_STARTED':
            if not created: raise InitError('PROGRESS_SEQUENCE_INVALID')
            started = True
        elif stage == 'GUEST_ENTRY_DISPATCH_RESOLVED':
            # Child guest thread may dispatch before the host thread records
            # MAIN_THREAD_STARTED (normal thread scheduling race).
            if not created: raise InitError('PROGRESS_SEQUENCE_INVALID')
        elif stage == 'OBSERVATION_WINDOW_COMPLETE':
            if not started or stage != stages[-1]:
                raise InitError('PROGRESS_SEQUENCE_INVALID')
        else:
            raise InitError('PROGRESS_SEQUENCE_INVALID')
    return stages


def result_text(result, stage='NOT_STARTED', observed=False, process='NOT_RUN',
                category='none'):
    allowed_results = {
        'INITIALIZATION_ENTRY_DISPATCH_OBSERVED_BOOT_BLOCKED',
        'STARTUP_PRECHECK_BLOCKED', 'INIT_ENTRY_UNRESOLVED',
        'INIT_TABLE_ENTRY_MISSING', 'STARTUP_CHILD_CRASH',
        'STARTUP_CHILD_TIMEOUT', 'STARTUP_NOT_REACHED', 'STARTUP_REPORT_INVALID',
    }
    allowed_processes = {'NOT_RUN','EXITED_ZERO','EXITED_NONZERO','TIMEOUT','START_FAILED'}
    allowed_categories = {'none','WINDOWS_REQUIRED','INPUT_INVALID','PRIVATE_LIBRARY_INVALID',
                          'OUTPUT_EXISTS','CHILD_START_FAILED','CHILD_NONZERO','CHILD_TIMEOUT',
                          'PROGRESS_FORMAT_INVALID','PROGRESS_SEQUENCE_INVALID',
                          'INTERNAL_ERROR'}
    if result not in allowed_results: result = 'STARTUP_PRECHECK_BLOCKED'
    if stage not in (*STAGES,'NOT_STARTED'): stage='NOT_STARTED'
    if process not in allowed_processes: process='NOT_RUN'
    if category not in allowed_categories: category='INTERNAL_ERROR'
    return '\n'.join([
        'MP4-04A first controlled Metroid initialization-entry attempt: MP4-0.1.17',
        'version=update_1.1.0; target=nn::init::Start; normal_play=DISABLED',
        'isolated_windows_child=YES; bounded_observation_ms=1000; supervisor_timeout_s=15',
        'private_game_material=LOCAL_ONLY; game_saves=NOT_COPIED; game_library=NOT_INSTALLED',
        'child_process='+process,
        'last_verified_stage='+stage,
        'guest_entry_dispatch_resolved='+('YES' if observed else 'NO'),
        'result='+result,
        'error_category='+category,
        'known_translation_blockers=STG:1; branch_fallback_events:239',
        'LIMITATION: resolving and dispatching nn::init::Start does not prove guest initialization completed, correct HLE services, stable execution or first game frame.',
        'DO NOT UPLOAD: local-private, progress or child logs, DLL, executable game code, keys, saves or memory dumps.',
    ])+'\n'


def classify(exit_code, timed_out, stages):
    """A launch that reached the translated initialization entry is an attempt,
    even when the child then crashed or timed out. Not a successful boot."""
    last = stages[-1] if stages else 'NOT_STARTED'
    observed = 'GUEST_ENTRY_DISPATCH_RESOLVED' in stages
    if 'INIT_SYMBOL_MISSING' in stages:
        return 'INIT_ENTRY_UNRESOLVED', last, False
    if 'INIT_FUNCTION_NOT_TRANSLATED' in stages:
        return 'INIT_TABLE_ENTRY_MISSING', last, False
    if observed:
        return 'INITIALIZATION_ENTRY_DISPATCH_OBSERVED_BOOT_BLOCKED', last, True
    if timed_out:
        return 'STARTUP_CHILD_TIMEOUT', last, False
    if exit_code not in (None,0):
        return 'STARTUP_CHILD_CRASH',last,False
    return 'STARTUP_NOT_REACHED',last,False


def validate(private,source,preview,make):
    if sys.platform != 'win32': raise InitError('WINDOWS_REQUIRED')
    main=verify_input(private,source)
    # MP4-ID1 note: historical diagnostic - the pre-ID1 preview\MP4ReCOMP\lasrecomp.exe install it was written for;
    # kept as it was (the current flow is Prepare, mp4_prepare.py, with mp4recomp.exe: mp4_host.py).
    exe=safe_file(preview/'MP4ReCOMP'/'lasrecomp.exe')
    out=private/'MP4-03B-abi'/'update'
    dll=safe_file(out/'lasgame-mp4-03b.dll')
    identity=full_library_id(private,source,out,make)
    sidecar=safe_file(Path(str(dll)+'.id'))
    if sidecar.read_text(encoding='ascii').strip() != identity:
        raise InitError('PRIVATE_LIBRARY_INVALID')
    info=inspect_dll(dll,identity)
    if not all(info[k] for k in ('export','host_import','embedded_id')):
        raise InitError('PRIVATE_LIBRARY_INVALID')
    return exe, main.parent, dll


def run(private,source,preview,make,report):
    if report.is_symlink() or report.exists():
        return result_text('STARTUP_PRECHECK_BLOCKED',category='OUTPUT_EXISTS'),False
    try:
        exe,exefs,dll=validate(private,source,preview,make)
    except Exception:
        return result_text('STARTUP_PRECHECK_BLOCKED',category='INPUT_INVALID'),False
    parent=private/'MP4-04A-init'/'update'
    if parent.is_symlink():
        return result_text('STARTUP_PRECHECK_BLOCKED',category='INPUT_INVALID'),False
    # Unique run folder prevents overwriting previous failed private reports.
    run_dir=parent/(time.strftime('%Y%m%dT%H%M%SZ',time.gmtime())+'-'+str(os.getpid()))
    if run_dir.exists() or run_dir.is_symlink():
        return result_text('STARTUP_PRECHECK_BLOCKED',category='OUTPUT_EXISTS'),False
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
    env['MP4_04A_INIT_CHILD']='1'
    env['LARECOMP_NO_LAUNCHER']='1'
    env['LARECOMP_HANG_DUMP']='0'
    rc=None; timed_out=False
    with log.open('wb') as f:
        try:
            p=subprocess.run([str(exe),'--mp4-init-child',str(exefs),str(dll),str(progress),str(romfs)],
                env=env,cwd=str(sandbox),stdout=f,stderr=subprocess.STDOUT,
                timeout=15,creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),check=False)
            rc=p.returncode
        except subprocess.TimeoutExpired:
            timed_out=True
        except OSError:
            return result_text('STARTUP_PRECHECK_BLOCKED',category='CHILD_START_FAILED',process='START_FAILED'),False
    process='TIMEOUT' if timed_out else ('EXITED_ZERO' if rc==0 else 'EXITED_NONZERO')
    if not progress.exists() or progress.is_symlink() or not progress.is_file():
        return result_text('STARTUP_CHILD_TIMEOUT' if timed_out else 'STARTUP_CHILD_CRASH',
                           process=process,category='CHILD_TIMEOUT' if timed_out else 'CHILD_NONZERO'),False
    try:
        stages=parse_stages(progress.read_text(encoding='ascii'))
    except (OSError,UnicodeError,InitError):
        return result_text('STARTUP_REPORT_INVALID',process=process,category='PROGRESS_FORMAT_INVALID'),False
    result,last,observed=classify(rc,timed_out,stages)
    category = 'CHILD_TIMEOUT' if timed_out else ('CHILD_NONZERO' if rc else 'none')
    return result_text(result,last,observed,process,category),observed


def main():
    p=argparse.ArgumentParser()
    p.add_argument('private',type=Path)
    p.add_argument('--source',type=Path,required=True)
    p.add_argument('--preview',type=Path,required=True)
    p.add_argument('--make',type=Path,required=True)
    p.add_argument('--report',type=Path,required=True)
    a=p.parse_args()
    if a.report.exists() or a.report.is_symlink():
        print('Previous 04A report exists; preserve it. No overwrite.')
        return 1
    try:
        result,observed=run(a.private.resolve(),a.source.resolve(),a.preview.resolve(),a.make,a.report)
    except Exception:
        result,observed=result_text('STARTUP_PRECHECK_BLOCKED',category='INTERNAL_ERROR'),False
    a.report.parent.mkdir(parents=True,exist_ok=True)
    a.report.write_text(result,encoding='utf-8')
    print(result)
    return 0 if observed else 1

if __name__=='__main__':
    raise SystemExit(main())
