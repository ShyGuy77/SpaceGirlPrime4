#!/usr/bin/env python3
"""MP4-03C: isolated Windows host ABI DLL load. NOT game boot / translation execution.

Game material and private child logs remain under local-private, while the
public metadata-only result is safe to share. Never copy a game DLL to preview.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from mp4_native_abi import full_library_id, inspect_dll

MODULES = ('main','sdk','subsdk0')
class ProbeError(Exception):
    pass


def safe_file(p):
    if p.is_symlink() or not p.is_file():
        raise ProbeError('PRIVATE_FILE_MISSING_OR_LINKED')
    return p


def verify_input(private, source):
    """Verify exact local version before allowing a DLL to enter an isolated process."""
    registry=json.loads((source/'tools/mp4inspect/build_registry.json').read_text(encoding='utf-8'))
    if registry['program_family'] != '010019A01E2F2000':
        raise ProbeError('TITLE_FAMILY_MISMATCH')
    update=private/'update'
    if update.is_symlink() or not update.is_dir():
        raise ProbeError('PRIVATE_UPDATE_DIRECTORY_MISSING')
    if hashlib.sha256(safe_file(update/'main.npdm').read_bytes()).hexdigest() != registry['update']['npdm_sha256']:
        raise ProbeError('UPDATE_NPDM_MISMATCH')
    for name in ('main','sdk','subsdk0','rtld'):
        file=safe_file(update/name)
        with file.open('rb') as f:
            hdr=f.read(0x60)
        if len(hdr) != 0x60 or hdr[:4] != b'NSO0' or hdr[0x40:0x60].hex() != registry['update'][name]:
            raise ProbeError('UPDATE_MODULE_BUILD_ID_MISMATCH')
    return update/'main'


def safe_child_parse(contents):
    """Strict allowlist: no arbitrary private stdout, stack traces, paths or game bytes."""
    if len(contents) > 4096:
        raise ProbeError('CHILD_REPORT_TOO_LARGE')
    pairs={}
    for line in contents.splitlines():
        if not line or '=' not in line:
            raise ProbeError('CHILD_REPORT_BAD_FORMAT')
        key,value=line.split('=',1)
        if key in pairs or key not in {'result','code','native_error','main','sdk','subsdk0'}:
            raise ProbeError('CHILD_REPORT_UNEXPECTED_FIELD')
        if key == 'result':
            if value not in {'VERSION_REJECTED','IDENTITY_FORMAT_ERROR','LOAD_BLOCKED','HOST_ABI_TABLES_PASS'}:
                raise ProbeError('CHILD_REPORT_BAD_RESULT')
        elif not re.fullmatch(r'\d{1,12}',value):
            raise ProbeError('CHILD_REPORT_BAD_COUNT')
        pairs[key]=value
    if 'result' not in pairs:
        raise ProbeError('CHILD_REPORT_MISSING_RESULT')
    if pairs['result']=='HOST_ABI_TABLES_PASS':
        if set(pairs) != {'result','code','native_error','main','sdk','subsdk0'} or pairs['code']!='0':
            raise ProbeError('CHILD_REPORT_INCONSISTENT')
        if any(int(pairs[name])<=0 or int(pairs[name])>10000000 for name in MODULES):
            raise ProbeError('CHILD_REPORT_BAD_COUNT')
    elif pairs['result']=='LOAD_BLOCKED' and not {'code','native_error'} <= pairs.keys():
        raise ProbeError('CHILD_REPORT_INCOMPLETE')
    return pairs


def render(result, details=None):
    details=details or {}
    lines=['MP4-03C controlled native Windows host ABI load: MP4-0.1.13',
           'version=update_1.1.0; project=MP4ReCOMP; expected_modules=main,sdk,subsdk0',
           'dll_load=ISOLATED_CHILD_ATTEMPT; game_execution=none; guest_function_invocation=none',
           'private_material=local_only; installed_exe_or_library_changed=none',
           'version_registry='+details.get('version_registry','NOT_VERIFIED'),
           'dll_static_abi='+details.get('dll_static_abi','NOT_VERIFIED'),
           'child_process='+details.get('child_process','NOT_RUN'),
           'host_abi_entry='+details.get('host_abi_entry','NOT_CALLED'),
           'module_table_counts='+details.get('module_table_counts','NOT_INSPECTED'),
           'native_error='+str(details.get('native_error',0)),
           'result='+result,
           'boot_gate=BLOCKED_PROVISIONAL_GUEST_ADDRESSES_STG_AND_BRANCH_FALLBACKS',
           'LIMITATION: LoadLibrary runs DLL initialization and the ABI host entry; success does not prove guest code boot, relocs, or GPU correctness.',
           'DO NOT UPLOAD: private child logs, DLL, objects, game modules, generated C, keys, saves.']
    return '\n'.join(lines)+'\n'


def run(private, source, preview, report, make):
    if sys.platform!='win32':
        raise ProbeError('WINDOWS_REQUIRED')
    if private.is_symlink() or not private.is_dir() or source.is_symlink() or not source.is_dir():
        raise ProbeError('SOURCE_OR_PRIVATE_DIRECTORY_INVALID')
    # MP4-ID1 note: historical diagnostic - the pre-ID1 preview\MP4ReCOMP\lasrecomp.exe install it was written for;
    # kept as it was (the current flow is Prepare, mp4_prepare.py, with mp4recomp.exe: mp4_host.py).
    exe=safe_file(preview/'MP4ReCOMP/lasrecomp.exe')
    main=verify_input(private,source)
    # Cross-check the experimental DLL and its sidecar against the exact host Makefile ID.
    old=private/'MP4-03B-abi/update'
    dll=safe_file(old/'lasgame-mp4-03b.dll')
    expected=full_library_id(private,source,old,make)
    idfile=safe_file(Path(str(dll)+'.id'))
    if idfile.read_text(encoding='ascii').strip() != expected:
        raise ProbeError('DLL_SIDECAR_ID_MISMATCH')
    static=inspect_dll(dll,expected)
    if not all(static[k] for k in ('export','host_import','embedded_id')):
        raise ProbeError('DLL_STATIC_CONTRACT_MISMATCH')
    details={'version_registry':'VERIFIED_UPDATE','dll_static_abi':'PASS'}
    work=private/'MP4-03C-load/update'
    if work.is_symlink():
        raise ProbeError('PRIVATE_OUTPUT_REDIRECTED')
    work.mkdir(parents=True,exist_ok=True)
    child=work/'child.private.txt'
    if child.exists() or report.exists():
        raise ProbeError('RESULT_ALREADY_EXISTS_NO_OVERWRITE')
    std=work/'child-process.private.log'
    if std.exists():
        raise ProbeError('PRIVATE_LOG_ALREADY_EXISTS')
    env=os.environ.copy()
    env['MP4_03C_PROBE_CHILD']='1'
    env.pop('LARECOMP_GAME_LIB',None)
    env.pop('LARECOMP_REEXEC_FORCE',None)
    env.pop('LARECOMP_SAMPLE',None)
    with std.open('wb') as log:
        try:
            proc=subprocess.run([str(exe),'--mp4-abi-child',str(main),str(dll),str(child)],
                         env=env,cwd=str(preview/'MP4ReCOMP'),stdout=log,stderr=subprocess.STDOUT,
                         timeout=70,creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),check=False)
        except subprocess.TimeoutExpired:
            details['child_process']='TIMEOUT_70S'
            return render('CHILD_TIMEOUT',details),False
        except OSError:
            details['child_process']='START_FAILED'
            return render('CHILD_START_FAILED',details),False
    details['child_process']='EXITED_'+('ZERO' if proc.returncode==0 else 'NONZERO')
    if not child.is_file() or child.is_symlink():
        return render('CHILD_NO_SAFE_REPORT',details),False
    parsed=safe_child_parse(child.read_text(encoding='ascii'))
    details['host_abi_entry']=parsed['result']
    details['native_error']=int(parsed.get('native_error',0))
    if parsed['result']=='HOST_ABI_TABLES_PASS' and proc.returncode==0:
        details['module_table_counts']=','.join(name+':'+parsed[name] for name in MODULES)
        return render('HOST_ABI_LOAD_PASS_BOOT_BLOCKED',details),True
    details['module_table_counts']='NOT_VALIDATED'
    if parsed['result']=='LOAD_BLOCKED':
        details['host_abi_entry']='BLOCKED_CODE_'+parsed['code']
    return render('HOST_ABI_LOAD_BLOCKED',details),False


def main_cli():
    p=argparse.ArgumentParser()
    p.add_argument('private',type=Path)
    p.add_argument('--source',type=Path,required=True)
    p.add_argument('--preview',type=Path,required=True)
    p.add_argument('--make',type=Path,required=True)
    p.add_argument('--report',type=Path,required=True)
    a=p.parse_args()
    try:
        result,passed=run(a.private.resolve(),a.source.resolve(),a.preview.resolve(),a.report,a.make)
    except (ProbeError,OSError,ValueError,KeyError,UnicodeError) as exc:
        category=str(exc) if isinstance(exc,ProbeError) else type(exc).__name__.upper()
        result=render('PRECHECK_BLOCKED',{'child_process':category})
        passed=False
    if a.report.exists():
        print('PROBE BLOCKED: previous public report exists; preserve it. No overwrite.')
        return 1
    a.report.parent.mkdir(parents=True,exist_ok=True)
    a.report.write_text(result,encoding='utf-8')
    print(result)
    return 0 if passed else 1

if __name__=='__main__':
    raise SystemExit(main_cli())
