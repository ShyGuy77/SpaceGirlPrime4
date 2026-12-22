"""MP4-ID1: the game library's program-file (host) check in runtime/gamelib.c, on synthetic PE DLLs.

A game DLL is accepted only when the one .exe it imports is the running program file (any letter case): the
harness is built as mp4recomp.exe and as lasrecomp.exe and must accept exactly the DLLs linked for itself. The
DLLs are made in memory (tools/mp4inspect/test_mp4_prepare_o1.make_fake_x64_dll); nothing is loaded or run.
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root/'tools/mp4inspect'))
from test_mp4_prepare_o1 import make_fake_x64_dll  # noqa: E402

source = (root/'runtime/gamelib.c').read_text(encoding='utf-8')
start = source.index('#ifdef _WIN32\nstatic bool read_at')
check = source[start + len('#ifdef _WIN32\n'):source.index('#else\nint gamelib_host_import')]
matches = source[source.index('// The library may be loaded by this program file'):source.index('// The places to look')]
if os.name == 'nt':
    prelude = '#include <windows.h>\n'
else:  # (the same code on another OS, with the few Windows calls it makes stood in for)
    prelude = r'''#include <strings.h>
#define MAX_PATH 260
typedef unsigned long DWORD;
static DWORD GetModuleFileNameA(void *h, char *b, DWORD n) { (void)h; snprintf(b, n, "C:\\x\\%s", getenv("TEST_SELF")); return (DWORD)strlen(b); }
#define _fseeki64 fseeko
#define _stricmp strcasecmp
'''
harness = r'''#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
''' + prelude + '#define MAX_HOST_NAME 260\n' + check + matches + r'''
int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        char other[MAX_HOST_NAME] = "";
        int r = gamelib_host_import(argv[i], other, sizeof other);
        printf("%d %s\n", r, other[0] ? other : "-");
        if (host_matches(argv[i], NULL, 0) != (gamelib_host_import(argv[i], NULL, 0) == 1)) return 3;
    }
    return 0;
}
'''
cc = shlex.split(os.environ.get('CC', 'clang'))
if not shutil.which(cc[0]):
    raise SystemExit('SKIP: no C compiler')
with tempfile.TemporaryDirectory(prefix='gamelib-host-') as directory:
    tmp = Path(directory)
    (tmp/'host.c').write_text(harness, encoding='utf-8')
    built = tmp/('mp4recomp.exe' if os.name == 'nt' else 'host')
    subprocess.run(cc + ['-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', str(tmp/'host.c'),
                         '-o', str(built)], check=True)
    dlls = {}
    for label, name in (('ours', b'mp4recomp.exe'), ('ours-upper', b'MP4ReCOMP.EXE'), ('legacy', b'lasrecomp.exe'),
                        ('other', b'other.exe'), ('none', b'KERNEL32.dll')):
        dlls[label] = tmp/f'{label}.dll'
        dlls[label].write_bytes(make_fake_x64_dll('752a55f3b820c47b-8275FBE1EC5191C2', import_name=name))
    (tmp/'not-pe.dll').write_bytes(b'MZ' + bytes(200)); dlls['not-pe'] = tmp/'not-pe.dll'
    dlls['missing'] = tmp/'missing.dll'

    def run(self_name):
        exe = built
        if os.name == 'nt' and self_name != built.name:
            exe = tmp/self_name; shutil.copyfile(built, exe)
        out = subprocess.run([str(exe), *map(str, dlls.values())], capture_output=True, text=True,
                             env=os.environ | {'TEST_SELF': self_name}, check=True).stdout.split('\n')
        return {k: tuple(line.split(' ', 1)) for k, line in zip(dlls, out)}

    got = run('mp4recomp.exe')
    assert got == {'ours': ('1', '-'), 'ours-upper': ('1', '-'), 'legacy': ('0', 'lasrecomp.exe'),
                   'other': ('0', 'other.exe'), 'none': ('-1', '-'), 'not-pe': ('-1', '-'), 'missing': ('-1', '-')}, got
    got = run('lasrecomp.exe')  # (the rollback pair: the old program file accepts only its own DLL)
    assert got['legacy'] == ('1', '-') and got['ours'] == ('0', 'mp4recomp.exe'), got
print('PASS: game DLL host check accepts only the running program file (any case); old/other/no-host/non-PE rejected')
