"""MP4-ID1: the Windows program file the game library is linked for, in one place for the tools.

The game code calls the runtime's functions through the import library made when the .exe is linked (Makefile
WIN_HOST: mp4recomp.exe -> mp4recomp.dll.a), so the game DLL's PE import directory names that .exe. A DLL linked
for another program file (lasrecomp.exe, before ID1) is not accepted for this one; Prepare relinks it from the
same objects (the game identity, the .id, does not depend on the program file's name).
"""
from pathlib import Path

HOST_STEM = 'mp4recomp'
HOST_MODULE = HOST_STEM + '.exe'          # what the game DLL must import (case-insensitive, as Windows compares)
IMPLIB_NAME = HOST_STEM + '.dll.a'
BUILD_REL = Path('build') / 'mp4-id1'     # the runtime build folder (claude-dev build.ps1: make B=build/mp4-id1)
LEGACY_HOST_MODULES = ('lasrecomp.exe',)  # earlier program files: named in messages, never accepted


def implib_path(source):
    """The import library the game DLL is linked against: made by linking the current program file."""
    return Path(source) / BUILD_REL / IMPLIB_NAME


def exe_imports(imports):
    """The .exe modules among a DLL's (lower-case) import names."""
    return sorted(i for i in imports if i.lower().endswith('.exe'))


def host_status(imports):
    """'OK' when the only .exe imported is this program file; else 'LEGACY:<name>', 'OTHER:<name>' or 'MISSING'."""
    exes = [e.lower() for e in exe_imports(imports)]
    if exes == [HOST_MODULE]:
        return 'OK'
    for e in exes:
        if e != HOST_MODULE:
            return ('LEGACY:' if e in LEGACY_HOST_MODULES else 'OTHER:') + e
    return 'MISSING'
