#!/usr/bin/env python3
"""PERF1-A: rebuild the MP4 game library from the SAME generated C at another optimisation level.

What it does (nothing here loads the DLL or runs game code):
  1. Proves the inputs are the ones the verified -O0 library (MP4-03A objects, MP4-03B link) was built from:
     - the runtime's GAMELIB_ID, asked from the real Makefile as MP4-03B did, must equal the id in
       lasgame-mp4-03b.dll.id (so the generator and cpu.h / simd.h / simd_fp.h / gamelib.h are unchanged);
     - every generated .c must hash to the source_hash in its MP4-03A stamp (the exact C the -O0 objects came from).
  2. Compiles every unit with the MP4-03A flags, only the -O level changed (O1; O1V = O1 + -DGUEST_VOLATILE; O2), into
     <local-private>/<run>/PERF1-<opt>/update/obj. Objects are reused only when their stamp (source hash, config digest,
     object hash) matches, so an interrupted build resumes and an O0 object can never enter an O1 library.
  3. Compiles gamelib_entry.c with the same identity string and links lasgame-perf1-<opt>.dll from dev-folder paths only
     (the response file is checked: every path must lie under the dev folder - the archive's paths in the MP4-03B
     response file are never read or reused).
  4. Checks the DLL statically (export lasgame_tables, import the program file - mp4_host.HOST_MODULE, mp4recomp.exe
     since MP4-ID1 - and nothing else .exe, embedded identity) and writes the .id sidecar
     and a build receipt (flags, compiler, input digest, timings, peak memory, sizes). The DLL's name does not match
     'lasgame-mp4-*.dll', so claude-dev's Find-GameDll keeps choosing the verified -O0 library for every other script.

The runtime's id cannot tell an O0 from an O1 library (it hashes the Makefile's flags, not these): the receipt next to
the DLL (<dll>.build.json) is the record of what it is. Private: objects, logs and the DLL stay under local-private.
"""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, FIRST_COMPLETED, wait

from mp4_native_compile import (MODULES, CompileError, categorize, check_toolchain, compiler_executable, flags,
                                link_library, private_location, response_quote, sha, validate_generation)
from mp4_host import BUILD_REL, HOST_MODULE, HOST_STEM, implib_path
from mp4_native_abi import AbiError, full_library_id, inspect_dll, make_runtime_id

OPT_LEVELS = {
    'O0': ['-O0'],  # explicit recovery/diagnostic build from accepted generated C (compatible matched pair)
    'O1': ['-O1'],
    'O1V': ['-O1', '-DGUEST_VOLATILE'],  # every guest load / store kept (runtime/cpu.h): the fallback if O1 hangs
    'O2': ['-O2'],
}
JOB_MEM = 1536 << 20   # budget per compile job (R1 measures <= 768 MiB per -O1 chunk of this game's lineage; 2x headroom)
GiB = 1 << 30


class OptError(Exception):
    pass


def opt_flags(source, opt):
    """The MP4-03A flags with only the optimisation level replaced (and GUEST_VOLATILE for O1V)."""
    base = flags(source)
    if base[0] != '-O0':
        raise OptError('UNEXPECTED_BASE_FLAGS')
    if opt not in OPT_LEVELS:
        raise OptError('UNKNOWN_OPT_LEVEL')
    return OPT_LEVELS[opt] + base[1:]


def _slashes(s):
    return str(s).replace('\\', '/')


def _norm_bundle_path(text, install):
    """REL-01D: normalize paths inside a standalone install to install-relative POSIX form so moving the folder keeps
    .o object stamps valid."""
    if install is None:
        return _slashes(text)
    prefix = ''
    val = str(text)
    for flag in ('-I', '-isystem'):
        if val.startswith(flag) and len(val) > len(flag):
            prefix, val = flag, val[len(flag):]
            break
    try:
        rel = Path(val).resolve().relative_to(install)
        return prefix + rel.as_posix()
    except (OSError, ValueError):
        return _slashes(text)


def _bundle_install_root(source):
    try:
        from mp4_bundle import is_bundle
        if is_bundle(source):
            return Path(source).resolve().parents[1]
    except Exception:
        pass
    return None


def config_digest(source, opt_list, cc, cc_version, legacy=False):
    """What every object depends on. Paths are hashed with '/' (CODE-AUDIT-01E, AUD01-014): MSYS2 Python spells them
    with '\\' unless MSYSTEM=UCRT64, which changed the digest and recompiled all 813 objects (Run 198R). The '/' form is
    the one the UCRT64 runs always wrote, so existing stamps match. legacy=True: the old raw spelling (also accepted).
    REL-01D: standalone bundle installs normalize install-internal paths so moving/renaming the install folder preserves
    object reuse."""
    parts = [sha(source / 'runtime' / h) for h in ('cpu.h', 'simd.h', 'simd_fp.h', 'gamelib.h')]
    install = None if legacy else _bundle_install_root(source)
    if legacy:
        flags_, cc_ = list(opt_list), str(cc)
    elif install is not None:
        flags_ = [_norm_bundle_path(f, install) for f in opt_list]
        cc_ = _norm_bundle_path(cc, install)
    else:
        flags_, cc_ = [_slashes(f) for f in opt_list], _slashes(cc)
    return hashlib.sha256(('\0'.join(parts) + '\0' + '\0'.join(flags_) + '\0' + cc_ + '\0' + cc_version)
                          .encode('utf-8')).hexdigest()


def write_atomic(path, text, encoding):
    """Write a small record beside the DLL in one step (temp file + rename): an interrupted publish never leaves a
    half-written .id / .build.json (CODE-AUDIT-01E, AUD01-014)."""
    path = Path(path)
    temp = path.with_name(path.name + '.part')
    temp.write_text(text, encoding=encoding)
    os.replace(temp, path)


# ------------------------------------------------------------------ host facts (Windows; harmless elsewhere)
def memory_status():
    """(total, available) physical memory in bytes, or (0, 0) when unknown."""
    if os.name == 'nt':
        class MS(ctypes.Structure):
            _fields_ = [('dwLength', ctypes.c_uint32), ('dwMemoryLoad', ctypes.c_uint32),
                        ('ullTotalPhys', ctypes.c_uint64), ('ullAvailPhys', ctypes.c_uint64),
                        ('ullTotalPageFile', ctypes.c_uint64), ('ullAvailPageFile', ctypes.c_uint64),
                        ('ullTotalVirtual', ctypes.c_uint64), ('ullAvailVirtual', ctypes.c_uint64),
                        ('ullAvailExtendedVirtual', ctypes.c_uint64)]
        m = MS()
        m.dwLength = ctypes.sizeof(MS)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)):
            return m.ullTotalPhys, m.ullAvailPhys
        return 0, 0
    try:
        info = {}
        for line in Path('/proc/meminfo').read_text().splitlines():
            k, v = line.split(':', 1)
            info[k] = int(v.split()[0]) * 1024
        return info.get('MemTotal', 0), info.get('MemAvailable', 0)
    except (OSError, ValueError):
        return 0, 0


def auto_jobs(cpus, avail):
    """Bounded parallelism: by memory (JOB_MEM each, 75% of what is free), by CPUs (two left for the desktop), max 24."""
    by_cpu = max(1, (cpus or 2) - 2)
    by_mem = max(1, int(avail * 0.75) // JOB_MEM) if avail else 4
    return max(1, min(by_cpu, by_mem, 24))


def keep_awake(on):
    """Windows: no system sleep while the build runs (an hour-long build must not stop when the PC idles)."""
    if os.name == 'nt':
        ES_CONTINUOUS, ES_SYSTEM_REQUIRED = 0x80000000, 0x00000001
        ctypes.windll.kernel32.SetThreadExecutionState(ES_CONTINUOUS | (ES_SYSTEM_REQUIRED if on else 0))


def peak_commit(proc):
    """A finished child's peak commit (bytes) from its still-open process handle; None when unknown."""
    if os.name != 'nt' or not getattr(proc, '_handle', None):
        return None
    class PMC(ctypes.Structure):
        _fields_ = [('cb', ctypes.c_uint32), ('PageFaultCount', ctypes.c_uint32),
                    ('PeakWorkingSetSize', ctypes.c_size_t), ('WorkingSetSize', ctypes.c_size_t),
                    ('QuotaPeakPagedPoolUsage', ctypes.c_size_t), ('QuotaPagedPoolUsage', ctypes.c_size_t),
                    ('QuotaPeakNonPagedPoolUsage', ctypes.c_size_t), ('QuotaNonPagedPoolUsage', ctypes.c_size_t),
                    ('PagefileUsage', ctypes.c_size_t), ('PeakPagefileUsage', ctypes.c_size_t)]
    c = PMC()
    c.cb = ctypes.sizeof(PMC)
    try:
        if ctypes.windll.kernel32.K32GetProcessMemoryInfo(ctypes.c_void_p(int(proc._handle)), ctypes.byref(c), c.cb):
            return int(c.PeakPagefileUsage)
    except (OSError, AttributeError, ValueError):
        pass
    return None


# ------------------------------------------------------------------ inputs
def validate_generation_dir(gen_dir, source):
    """Validate a regenerated C folder (same checks as mp4_native_compile.validate_generation)."""
    gen_dir = Path(gen_dir)
    if gen_dir.is_symlink() or not gen_dir.is_dir():
        raise CompileError('MISSING_GENERATED_MODULE')
    registry = json.loads((source / 'tools' / 'mp4inspect' / 'build_registry.json').read_text(encoding='utf-8'))
    units, statuses = [], {}
    for name in MODULES:
        folder = gen_dir / name
        summary = folder / 'diagnostic-summary.json'
        if folder.is_symlink() or not folder.is_dir() or summary.is_symlink() or not summary.is_file():
            raise CompileError('MISSING_FULL_GENERATION_SUMMARY')
        info = json.loads(summary.read_text(encoding='utf-8'))
        expected = str(registry['update'][name]).lower()[:16]
        if info.get('module') != name or info.get('build_id', '').lower() != expected:
            raise CompileError('MODULE_VERSION_MISMATCH')
        if info.get('full_generation') is not True or info.get('generated_functions') != info.get('discovered_functions'):
            raise CompileError('NOT_A_FULL_GENERATOR_PASS')
        if info.get('instruction_sites_classified') != info.get('total_text_instructions'):
            raise CompileError('INCOMPLETE_INSTRUCTION_CLASSIFICATION')
        chunks = info.get('chunks')
        if not isinstance(chunks, int) or not 1 <= chunks <= 20000:
            raise CompileError('INVALID_CHUNK_COUNT')
        expected_files = [folder / f'{name}_{i:03d}.c' for i in range(chunks)] + [folder / f'{name}_table.c']
        actual = list(folder.glob('*.c'))
        if len(actual) != len(expected_files) or set(actual) != set(expected_files):
            raise CompileError('CHUNK_INVENTORY_MISMATCH')
        if any(p.is_symlink() or not p.is_file() for p in expected_files):
            raise CompileError('SYMLINK_OR_MISSING_GENERATED_C')
        units += [(name, path) for path in expected_files]
        statuses[name] = dict(chunks=chunks, unsupported=int(info.get('unsupported_total', -1)),
                              fallbacks=int(info.get('computed_br_all_labels_fallback', -1)))
    build_id = gen_dir / 'main' / 'main_build_id.txt'
    if build_id.is_symlink() or not build_id.is_file():
        raise CompileError('MAIN_BUILD_ID_MISSING')
    if not re.fullmatch(r'[0-9A-Fa-f]{16,80}', build_id.read_text(encoding='ascii').strip()):
        raise CompileError('MAIN_BUILD_ID_INVALID')
    return units, statuses


def build_obj_cache(cache_root, cfg):
    """Index verified compiled objects under cache_root by (module, source_hash) for identical config_digest.
    cfg: one digest, or a set of digests that all count as identical (the '/' and the legacy spelling)."""
    accept = {cfg} if isinstance(cfg, str) else set(cfg)
    index = {}
    if not cache_root:
        return index
    cache_root = Path(cache_root)
    if cache_root.is_symlink() or not cache_root.is_dir():
        return index
    for mod_dir in sorted(cache_root.iterdir()):
        if mod_dir.is_symlink() or not mod_dir.is_dir():
            continue
        mod = mod_dir.name
        for stamp in sorted(mod_dir.glob('*.stamp.json')):
            if stamp.is_symlink() or not stamp.is_file():
                continue
            obj = stamp.with_name(stamp.name[:-len('.stamp.json')] + '.o')
            if obj.is_symlink() or not obj.is_file():
                continue
            try:
                info = json.loads(stamp.read_text(encoding='utf-8'))
            except (OSError, ValueError):
                continue
            if info.get('config') not in accept:
                continue
            sh, oh = info.get('source_hash'), info.get('object_hash')
            if sh and oh and (mod, sh) not in index:
                index[(mod, sh)] = (obj, oh)
    return index


def verify_inputs(root, units, allow_change):
    """Every generated unit must be the C the verified -O0 objects were compiled from (MP4-03A stamps)."""
    base = root / 'MP4-03A-built' / 'update' / 'obj'
    hashes, same, changed, missing = {}, 0, [], 0
    for module, path in units:
        digest = sha(path)
        hashes[path] = digest
        stamp = base / module / (path.stem + '.stamp.json')
        try:
            old = json.loads(stamp.read_text(encoding='utf-8')).get('source_hash')
        except (OSError, ValueError):
            old = None
        if old is None:
            missing += 1
        elif old == digest:
            same += 1
        else:
            changed.append(path.stem)
    if (changed or missing) and not allow_change:
        raise OptError('GENERATED_C_DIFFERS_FROM_O0_BUILD' if changed else 'O0_STAMPS_MISSING')
    combined = hashlib.sha256('\n'.join(f'{m}/{p.stem}:{hashes[p]}' for m, p in units).encode('ascii')).hexdigest()
    return hashes, {'units': len(units), 'same_as_o0': same, 'changed': len(changed), 'o0_stamp_missing': missing,
                    'inputs_sha256': combined}


def verify_identity(root, source, out, make, gen_dir=None, allow_id_change=False):
    """The identity the runtime checks (make GAMELIB_ID + main build ID) must equal the verified -O0 library's
    unless allow_id_change is set for a generator-fix or fresh -O1 build."""
    o0 = root / 'MP4-03B-abi' / 'update' / 'lasgame-mp4-03b.dll'
    sidecar = Path(str(o0) + '.id')
    has_o0 = o0.is_file() and sidecar.is_file()
    if not has_o0 and not (allow_id_change and gen_dir is not None):
        raise OptError('VERIFIED_O0_LIBRARY_MISSING')
    o0_id = sidecar.read_text(encoding='ascii').strip() if has_o0 else None
    if gen_dir is not None:
        registry = json.loads((source / 'tools' / 'mp4inspect' / 'build_registry.json').read_text(encoding='utf-8'))
        build_id_path = Path(gen_dir) / 'main' / 'main_build_id.txt'
        if build_id_path.is_symlink() or not build_id_path.is_file():
            raise AbiError('MISSING_PRIVATE_BUILD_ID')
        build_id = build_id_path.read_text(encoding='ascii').strip()
        prefix = build_id[:16].upper()
        if prefix.lower() != registry['update']['main'][:16].lower():
            raise AbiError('MAIN_BUILD_ID_REGISTRY_MISMATCH')
        identity = make_runtime_id(source, out, make) + '-' + prefix
    else:
        identity = full_library_id(root, source, out, make)
    if o0_id is not None and identity != o0_id and not allow_id_change:
        raise OptError('RUNTIME_ID_CHANGED_SINCE_O0_BUILD_REGENERATE_FIRST')
    return identity, (o0 if has_o0 else None)


# ------------------------------------------------------------------ compile
def compile_unit(cc, opt_list, src, src_hash, out, cfg, prio, cache_entry=None):
    """('cached'|'compiled'|'error', category, seconds, peak bytes or None)."""
    out.parent.mkdir(parents=True, exist_ok=True)
    stamp, log = out.with_suffix('.stamp.json'), out.with_suffix('.private.log')
    if out.is_file() and not out.is_symlink() and stamp.is_file():
        try:
            if json.loads(stamp.read_text(encoding='utf-8')) == {'source_hash': src_hash, 'config': cfg,
                                                                  'object_hash': sha(out)}:
                return 'cached', '', 0.0, None
        except (ValueError, OSError):
            pass
    if cache_entry is not None:
        cached_obj, cached_oh = cache_entry
        if cached_obj.is_file() and not cached_obj.is_symlink() and sha(cached_obj) == cached_oh:
            temp = out.with_suffix('.o.part')
            temp.unlink(missing_ok=True)
            shutil.copyfile(cached_obj, temp)
            if sha(temp) == cached_oh:
                os.replace(temp, out)
                stamp.write_text(json.dumps({'source_hash': src_hash, 'config': cfg, 'object_hash': cached_oh},
                                            sort_keys=True) + '\n', encoding='utf-8')
                return 'cached', '', 0.0, None
            temp.unlink(missing_ok=True)
    stamp.unlink(missing_ok=True)
    temp = out.with_suffix('.o.part')
    temp.unlink(missing_ok=True)
    cmd = [cc, *opt_list, '-c', str(src), '-o', str(temp)]
    t0 = time.monotonic()
    try:
        kw = {'creationflags': 0x00004000} if os.name == 'nt' else {}  # BELOW_NORMAL_PRIORITY_CLASS: the PC stays usable
        if not prio:
            kw = {}
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
        raw, _ = proc.communicate()
        peak = peak_commit(proc)
    except OSError:
        temp.unlink(missing_ok=True)
        return 'error', 'COMPILER_START_FAILED', 0.0, None
    secs = time.monotonic() - t0
    text = raw.decode('utf-8', errors='replace')
    log.write_text(text, encoding='utf-8', errors='replace')
    if proc.returncode or not temp.is_file() or temp.stat().st_size == 0:
        temp.unlink(missing_ok=True)
        return 'error', categorize(text, proc.returncode), secs, peak
    os.replace(temp, out)
    stamp.write_text(json.dumps({'source_hash': src_hash, 'config': cfg, 'object_hash': sha(out)}, sort_keys=True) + '\n',
                     encoding='utf-8')
    return 'compiled', '', secs, peak


def build_entry(cc, opt_list, source, out, identity, cc_version):
    entry = source / 'tools' / 'gamelib_entry.c'
    obj, stamp = out / 'gamelib_entry.o', out / 'gamelib_entry.stamp.json'
    install = _bundle_install_root(source)
    norm_flags = [_norm_bundle_path(f, install) for f in opt_list]
    norm_cc = _norm_bundle_path(cc, install)
    cfg = hashlib.sha256((identity + sha(entry) + sha(source / 'runtime' / 'gamelib.h') +
                          '\0'.join(norm_flags) + norm_cc + cc_version).encode('utf-8')).hexdigest()
    if obj.is_file() and stamp.is_file():
        try:
            if json.loads(stamp.read_text(encoding='ascii')) == {'config': cfg, 'object_hash': sha(obj)}:
                return obj
        except (OSError, ValueError):
            pass
    temp = out / 'gamelib_entry.o.part'
    temp.unlink(missing_ok=True)
    r = subprocess.run([cc, *opt_list, '-DGAMELIB_ID="' + identity + '"', '-c', str(entry), '-o', str(temp)],
                       capture_output=True, text=True, errors='replace')
    (out / 'entry-compiler.private.log').write_text((r.stdout or '') + (r.stderr or ''), encoding='utf-8', errors='replace')
    if r.returncode or not temp.is_file():
        temp.unlink(missing_ok=True)
        raise OptError('ENTRY_COMPILE_FAILED')
    os.replace(temp, obj)
    stamp.write_text(json.dumps({'config': cfg, 'object_hash': sha(obj)}) + '\n', encoding='ascii')
    return obj


def check_link_paths(paths, dev_root):
    """Every linked file must be a real file under the dev folder (never the master archive)."""
    dev_root = dev_root.resolve()
    for p in paths:
        rp = Path(p).resolve()
        try:
            rp.relative_to(dev_root)
        except ValueError:
            raise OptError('LINK_INPUT_OUTSIDE_DEV_FOLDER') from None
        if rp.is_symlink() or not rp.is_file():
            raise OptError('LINK_INPUT_MISSING')
        response_quote(rp)  # (no quote / newline in a path)


def pe_sections(path):
    """{section name: virtual size} from the PE header only."""
    with open(path, 'rb') as f:
        head = f.read(8192)
    pe = int.from_bytes(head[0x3c:0x40], 'little')
    n = int.from_bytes(head[pe + 6:pe + 8], 'little')
    opt_size = int.from_bytes(head[pe + 20:pe + 22], 'little')
    tab = pe + 24 + opt_size
    out = {}
    for i in range(n):
        s = tab + 40 * i
        if s + 40 > len(head):
            break
        name = head[s:s + 8].rstrip(b'\0').decode('ascii', errors='replace')
        out[name] = int.from_bytes(head[s + 8:s + 12], 'little')
    return out


def fmt_s(s):
    return f'{int(s // 3600)}h{int(s % 3600 // 60):02d}m{int(s % 60):02d}s' if s >= 3600 else f'{int(s // 60)}m{int(s % 60):02d}s'


def run(root, source, opt, cc, make, jobs, report, allow_change, prio=True,
        gen_dir=None, out_dir=None, dll_name=None, cache_from=None, allow_id_change=False, status_file=None):
    if gen_dir is None:
        root, source = private_location(root, source)
    else:  # (AUD01-002B: a fresh Prepare has only --gen-dir's generated C, no MP4-02B-generated history)
        if root.is_symlink() or not root.is_dir():
            raise OptError('INVALID_PRIVATE_PARENT')
        root, source = root.resolve(strict=True), source.resolve(strict=True)
        if root == source or source in root.parents:
            raise OptError('PRIVATE_DATA_INSIDE_SOURCE')
    if not (source / '.git').is_dir():
        from mp4_bundle import is_bundle  # (AUD01-002B: an installation's Prepare files, mp4_bundle.py)
        if not is_bundle(source):
            raise OptError('SOURCE_NOT_GIT')
    dev_root = source.parent
    if root.resolve() != dev_root and dev_root not in root.resolve().parents:
        raise OptError('PRIVATE_ROOT_OUTSIDE_DEV_FOLDER')
    if report and source in report.resolve().parents:
        raise OptError('REPORT_INSIDE_SOURCE')
    cc = compiler_executable(cc)
    cc_version = check_toolchain(cc)
    opt_list = opt_flags(source, opt)
    if gen_dir is not None:
        gen_dir = Path(gen_dir).resolve()
        if dev_root not in gen_dir.parents:
            raise OptError('GEN_DIR_OUTSIDE_DEV_FOLDER')
        units, statuses = validate_generation_dir(gen_dir, source)
    else:
        units, statuses = validate_generation(root)
    out = Path(out_dir).resolve() if out_dir is not None else (root / f'PERF1-{opt}' / 'update')
    if dev_root not in out.parents:
        raise OptError('OUT_DIR_OUTSIDE_DEV_FOLDER')
    if out.is_symlink():
        raise OptError('OUTPUT_SYMLINKED')
    out.mkdir(parents=True, exist_ok=True)
    started = time.time()
    print(f'[perf1] {opt}: flags {" ".join(f for f in opt_list if not f.startswith("-I"))}', flush=True)
    print(f'[perf1] compiler: {cc_version}', flush=True)

    identity, o0_dll = verify_identity(root, source, out, make, gen_dir=gen_dir, allow_id_change=allow_id_change)
    if allow_id_change:
        print(f'[perf1] runtime id: {identity} (generator-fix rebuild; verified -O0 library untouched)', flush=True)
    else:
        print('[perf1] runtime id matches the verified -O0 library (generator and headers unchanged since MP4-03B)', flush=True)
    t = time.monotonic()
    hashes, inputs = verify_inputs(root, units, allow_change)
    print(f'[perf1] generated C: {inputs["same_as_o0"]}/{inputs["units"]} units identical to the -O0 build\'s inputs '
          f'({time.monotonic() - t:.0f}s to hash)', flush=True)
    total_mem, avail = memory_status()
    if shutil_free(out) < 8 * GiB:
        raise OptError('LESS_THAN_8_GIB_FREE_DISK')
    if not jobs:
        jobs = auto_jobs(os.cpu_count(), avail)
    print(f'[perf1] {jobs} compile jobs (CPUs {os.cpu_count()}, RAM free {avail / GiB:.1f} of {total_mem / GiB:.1f} GiB)', flush=True)

    cfg = config_digest(source, opt_list, cc, cc_version)
    cache_index = build_obj_cache(cache_from, {cfg, config_digest(source, opt_list, cc, cc_version, legacy=True)})
    if cache_index:
        print(f'[perf1] content-hash object cache: {len(cache_index)} verified objects indexed from {cache_from}', flush=True)
    planned = sorted(((m, p, out / 'obj' / m / (p.stem + '.o'), p.stat().st_size) for m, p in units),
                     key=lambda u: -u[3])  # (largest first: the slow giants don't end up last, alone)
    total_bytes = sum(u[3] for u in planned)
    done_bytes, counts, errors, timing = 0, dict(compiled=0, cached=0, failed=0), {}, []
    retry = []
    t_start = time.monotonic()
    last_print = 0.0
    lock = threading.Lock()
    def write_compile_status(done_units, total_units, stage='COMPILING_NATIVE'):
        if not status_file:
            return
        try:
            tmp = Path(status_file).with_suffix('.tmp')
            tmp.write_text(f'stage={stage}\ncategory=NONE\nunits_done={done_units}\nunits_total={total_units}\n',
                           encoding='ascii', newline='\n')  # (Run 208c: the launcher refuses a line ending in \r)
            os.replace(tmp, status_file)
        except OSError:
            pass

    write_compile_status(0, len(planned))
    keep_awake(True)
    try:
        with ThreadPoolExecutor(max_workers=jobs) as ex:
            running, cursor = {}, 0
            while cursor < len(planned) or running:
                while cursor < len(planned) and len(running) < jobs:
                    m, p, o, size = planned[cursor]
                    cursor += 1
                    ce = cache_index.get((m, hashes[p]))
                    running[ex.submit(compile_unit, cc, opt_list, p, hashes[p], o, cfg, prio, ce)] = (m, p, o, size)
                finished, _ = wait(running, return_when=FIRST_COMPLETED, timeout=60)
                for fut in finished:
                    m, p, o, size = running.pop(fut)
                    state, why, secs, peak = fut.result()
                    with lock:
                        done_bytes += size
                        if state == 'error':
                            if why == 'RESOURCE_EXHAUSTION':
                                retry.append((m, p, o, size))
                            else:
                                counts['failed'] += 1
                                errors[why] = errors.get(why, 0) + 1
                                print(f'[perf1] {p.stem}: compiler blocker ({why}); details kept private', flush=True)
                        else:
                            counts[state] += 1
                            if state == 'compiled':
                                timing.append({'unit': f'{m}/{p.stem}', 'c_bytes': size, 'seconds': round(secs, 2),
                                               'peak_commit_mib': round(peak / (1 << 20)) if peak else None})
                        write_compile_status(counts['compiled'] + counts['cached'], len(planned))
                el = time.monotonic() - t_start
                if el - last_print >= 30 or (not running and cursor >= len(planned)):
                    last_print = el
                    frac = done_bytes / total_bytes if total_bytes else 1
                    eta = (el / frac - el) if 0.02 < frac < 1 else 0
                    print(f'[perf1] {counts["compiled"] + counts["cached"]}/{len(planned)} units '
                          f'({frac * 100:.0f}% of the C), {fmt_s(el)} elapsed'
                          + (f', about {fmt_s(eta)} left' if eta else '')
                          + (f', {counts["failed"]} failed' if counts['failed'] else ''), flush=True)
                if counts['failed'] >= 4:
                    print('[perf1] stopping after 4 compiler blockers', flush=True)
                    for f in running:
                        f.cancel()
                    break
        for m, p, o, size in retry:  # (out of memory with others running: once more, alone)
            print(f'[perf1] {p.stem}: out of memory with {jobs} jobs - retrying alone', flush=True)
            state, why, secs, peak = compile_unit(cc, opt_list, p, hashes[p], o, cfg, prio)
            if state == 'error':
                counts['failed'] += 1
                errors[why] = errors.get(why, 0) + 1
            else:
                counts[state] += 1
                timing.append({'unit': f'{m}/{p.stem}', 'c_bytes': size, 'seconds': round(secs, 2),
                               'peak_commit_mib': round(peak / (1 << 20)) if peak else None, 'retried_alone': True})
                write_compile_status(counts['compiled'] + counts['cached'], len(planned))
    finally:
        keep_awake(False)
    compile_secs = time.monotonic() - t_start
    (out / 'unit-timing.private.json').write_text(json.dumps(sorted(timing, key=lambda r: -r['seconds']), indent=1),
                                                   encoding='utf-8')
    receipt = {
        'what': 'MP4ReCOMP PERF1 game library, rebuilt from the MP4-03A generated C at another optimisation level',
        'opt': opt, 'flags': [f for f in opt_list if not f.startswith('-I')], 'compiler': cc_version,
        'config_digest': cfg, 'identity': identity, 'inputs': inputs,
        'module_status': statuses, 'jobs': jobs, 'ram_total_gib': round(total_mem / GiB, 1),
        'units': counts, 'failure_categories': errors,
        'compile_wall_seconds': round(compile_secs), 'compile_cpu_seconds_compiled_units': round(sum(r['seconds'] for r in timing)),
        'slowest_units': sorted(timing, key=lambda r: -r['seconds'])[:15],
        'peak_commit_mib_max': max([r['peak_commit_mib'] or 0 for r in timing] or [0]) or None,
        'o0_library': ({'name': o0_dll.name, 'bytes': o0_dll.stat().st_size} if o0_dll is not None else None),
    }
    result = 'COMPILER_BLOCKERS'
    dll = out / (dll_name if dll_name else f'lasgame-perf1-{opt.lower()}.dll')
    if not counts['failed'] and counts['compiled'] + counts['cached'] == len(planned):
        # UIX-03: emit truthful indeterminate status (0/0) during linking; READY/100% only appears after VALIDATING.
        write_compile_status(0, 0, stage='LINKING_ABI')
        entry = build_entry(cc, opt_list, source, out, identity, cc_version)
        implib = implib_path(source)
        host_exe = source / BUILD_REL / (HOST_STEM + '.exe')
        receipt['host'] = {'module': HOST_MODULE, 'implib': str(implib.relative_to(source)).replace('\\', '/'),
                           'implib_sha256': sha(implib) if implib.is_file() else None,
                           'exe_sha256': sha(host_exe) if host_exe.is_file() else None}
        order = [out / 'obj' / m / (p.stem + '.o') for m, p in units]  # (the MP4-03B order: modules, chunks, table)
        check_link_paths([*order, entry, implib], dev_root)
        t = time.monotonic()
        staged = out / 'link-new' / dll.name
        staged.parent.mkdir(exist_ok=True)
        linked = link_library(cc, [*order, entry], implib, staged, out)
        receipt['link_seconds'] = round(time.monotonic() - t)
        if linked != 'LINKED':
            result = 'LINKER_BLOCKER'
            receipt['link_status'] = linked
        else:
            ins = inspect_dll(staged, identity)
            receipt['static_checks'] = ins
            if not (ins['export'] and ins['host_import'] and ins['embedded_id']):
                result = 'ABI_STATIC_MISMATCH'
            else:
                os.replace(staged, dll)
                write_atomic(str(dll) + '.id', identity + '\n', 'ascii')
                sec = pe_sections(dll)
                receipt['dll'] = {'name': dll.name, 'bytes': dll.stat().st_size, 'sha256': sha(dll),
                                  'text_bytes': sec.get('.text'), 'sections': sec}
                if o0_dll is not None:
                    o0_sec = pe_sections(o0_dll)
                    receipt['o0_library']['text_bytes'] = o0_sec.get('.text')
                result = 'LINKED_NOT_YET_RUN'
    receipt['result'] = result
    receipt['finished_utc'] = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
    receipt['wall_seconds'] = round(time.time() - started)
    text = json.dumps(receipt, indent=1)
    if result == 'LINKED_NOT_YET_RUN':
        write_atomic(str(dll) + '.build.json', text + '\n', 'utf-8')
    if report:
        report.parent.mkdir(parents=True, exist_ok=True)
        report.write_text(text + '\n', encoding='utf-8')
    print(f'[perf1] compile {fmt_s(compile_secs)} with {jobs} jobs: {counts["compiled"]} compiled, '
          f'{counts["cached"]} reused, {counts["failed"]} failed', flush=True)
    if 'dll' in receipt:
        d = receipt['dll']
        o0_info = ''
        if receipt.get('o0_library') and receipt['o0_library'].get('text_bytes'):
            o0_info = f'; -O0 .text {receipt["o0_library"]["text_bytes"] / (1 << 20):.0f} MiB'
        print(f'[perf1] {d["name"]}: {d["bytes"] / (1 << 20):.0f} MiB (.text {(d["text_bytes"] or 0) / (1 << 20):.0f} MiB{o0_info})', flush=True)
    print('[perf1] RESULT=' + result, flush=True)
    return 0 if result == 'LINKED_NOT_YET_RUN' else 1


def shutil_free(path):
    import shutil
    return shutil.disk_usage(path).free


def main():
    p = argparse.ArgumentParser(description='PERF1: rebuild the MP4 game library at another -O level (never loads it)')
    p.add_argument('local_private', type=Path, help='the local-private run folder holding MP4-02B-generated')
    p.add_argument('--source', required=True, type=Path)
    p.add_argument('--clang', required=True)
    p.add_argument('--make', help='Developer builds only. Installed builds use the bundle manifest.')
    p.add_argument('--opt', choices=sorted(OPT_LEVELS), default='O1')
    p.add_argument('--jobs', type=int, default=0, help='0: by free memory and CPUs')
    p.add_argument('--report', type=Path, default=None)
    p.add_argument('--allow-input-change', action='store_true',
                   help='build even if the generated C differs from the -O0 build (not a clean A/B then)')
    p.add_argument('--allow-id-change', action='store_true',
                   help='build even if GAMELIB_ID changed since the -O0 build (generator fix rebuild)')
    p.add_argument('--gen-dir', type=Path, default=None,
                   help='alternate generated C root holding main/, sdk/, subsdk0/')
    p.add_argument('--out-dir', type=Path, default=None,
                   help='alternate output directory for obj/ and the linked DLL')
    p.add_argument('--dll-name', default=None,
                   help='alternate output DLL filename (default lasgame-perf1-<opt>.dll)')
    p.add_argument('--cache-from', type=Path, default=None,
                   help='existing obj/ root to reuse verified objects from by (module, source_hash, config_digest)')
    p.add_argument('--status-file', type=Path, default=None,
                   help='optional launcher status file updated with COMPILING_NATIVE progress')
    p.add_argument('--normal-priority', action='store_true')
    a = p.parse_args()
    if not a.make:
        from mp4_bundle import is_bundle
        if not is_bundle(a.source):
            p.error('a developer build requires --make')
    if not 0 <= a.jobs <= 32:
        p.error('jobs must be 0..32')
    try:
        return run(a.local_private, a.source, a.opt, a.clang, a.make, a.jobs, a.report, a.allow_input_change,
                   prio=not a.normal_priority, gen_dir=a.gen_dir, out_dir=a.out_dir, dll_name=a.dll_name,
                   cache_from=a.cache_from, allow_id_change=a.allow_id_change, status_file=a.status_file)
    except (OptError, CompileError, AbiError, OSError, ValueError, KeyError) as err:
        cat = str(err) if isinstance(err, (OptError, CompileError, AbiError)) else type(err).__name__
        print('[perf1] STOPPED: ' + cat, file=sys.stderr, flush=True)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
