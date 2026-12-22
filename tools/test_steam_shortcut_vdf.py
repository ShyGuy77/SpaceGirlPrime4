"""MP4-ID1: Steam shortcut retarget (runtime/steam_shortcut_vdf.cpp), built and run on this machine.

An existing shortcut that starts lasrecomp.exe must be pointed at mp4recomp.exe in place, keeping its appid (Steam
files artwork and controller settings under it), name, launch options and tags; other shortcuts stay byte-identical.
Nothing touches a real Steam folder: the databases are made in memory.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
harness = r'''
#include "steam_shortcut_vdf.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
using B = std::vector<uint8_t>;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++fails; } } while (0)
static size_t find(const B& b, const std::string& s, size_t from = 0) {
    for (size_t i = from; i + s.size() <= b.size(); ++i) if (!std::memcmp(b.data() + i, s.data(), s.size())) return i;
    return std::string::npos;
}
static std::vector<uint8_t> appid_after(const B& b, const std::string& exe) {
    // the 4 appid bytes of the entry whose Exe is 'exe' (appid is written first, before Exe)
    size_t e = find(b, std::string("Exe") + '\0' + exe + '\0');
    size_t a = std::string::npos, p = 0;
    for (;;) { size_t n = find(b, std::string("appid") + '\0', p); if (n == std::string::npos || n > e) break; a = n; p = n + 1; }
    if (e == std::string::npos || a == std::string::npos) return {};
    return B(b.begin() + a + 6, b.begin() + a + 10);
}
int main() {
    const std::string old_exe = "\"D:\\Games\\MP4ReCOMP\\lasrecomp.exe\"", new_exe = "\"D:\\Games\\MP4ReCOMP\\mp4recomp.exe\"";
    const std::string dir = "\"D:\\Games\\MP4ReCOMP\\\"", other = "\"C:\\Other\\game.exe\"";
    std::string err; bool dup = false, ret = false;
    B db, out;
    CHECK(za_steam_vdf_insert({}, other, "\"C:\\Other\\\"", "Other", db, dup, err));
    CHECK(za_steam_vdf_insert(B(db), old_exe, dir, "ZA Recomp Custom", db, dup, err));
    B before = db; auto old_id = appid_after(db, old_exe); CHECK(old_id.size() == 4);
    // 1. retarget the legacy entry in place
    CHECK(za_steam_vdf_retarget(db, old_exe, new_exe, dir, out, ret, dup, err)); CHECK(ret); CHECK(!dup);
    CHECK(za_steam_vdf_contains(out, new_exe, err)); CHECK(!za_steam_vdf_contains(out, old_exe, err));
    CHECK(appid_after(out, new_exe) == old_id);
    CHECK(find(out, std::string("AppName") + '\0' + "ZA Recomp Custom" + '\0') != std::string::npos);
    CHECK(find(out, std::string("icon") + '\0' + new_exe + '\0') != std::string::npos);
    CHECK(out.size() == before.size() + 2 * (new_exe.size() - old_exe.size()));
    // the other shortcut (written first) is untouched
    size_t first_old = find(before, std::string("1") + '\0');
    CHECK(first_old != std::string::npos && std::equal(before.begin(), before.begin() + first_old, out.begin()));
    // 2. running again is a no-op (already present)
    B again; CHECK(za_steam_vdf_retarget(out, old_exe, new_exe, dir, again, ret, dup, err)); CHECK(dup); CHECK(!ret); CHECK(again == out);
    // 3. no legacy entry: unchanged, caller inserts
    B none, ins; CHECK(za_steam_vdf_insert({}, other, "\"C:\\Other\\\"", "Other", none, dup, err));
    CHECK(za_steam_vdf_retarget(none, old_exe, new_exe, dir, ins, ret, dup, err)); CHECK(!ret); CHECK(!dup); CHECK(ins == none);
    // 4. case and slash differences still match the legacy entry
    B mixed; CHECK(za_steam_vdf_retarget(db, "\"d:/games/mp4recomp/LASRECOMP.EXE\"", new_exe, dir, mixed, ret, dup, err)); CHECK(ret);
    // 5. corrupt database: refused, output untouched
    B bad = db; bad.resize(bad.size() - 5); B sentinel{1, 2, 3};
    CHECK(!za_steam_vdf_retarget(bad, old_exe, new_exe, dir, sentinel, ret, dup, err)); CHECK(sentinel == (B{1, 2, 3})); CHECK(!err.empty());
    // 6. the icon is left alone when the user set a custom one
    B custom; CHECK(za_steam_vdf_insert({}, old_exe, dir, "MP4", custom, dup, err));
    size_t icon = find(custom, std::string("icon") + '\0' + old_exe + '\0');
    CHECK(icon != std::string::npos);
    if (icon != std::string::npos) {
        std::string png = "\"C:\\art.png\""; size_t at = icon + 5;
        custom.erase(custom.begin() + at, custom.begin() + at + old_exe.size()); custom.insert(custom.begin() + at, png.begin(), png.end());
        B o; CHECK(za_steam_vdf_retarget(custom, old_exe, new_exe, dir, o, ret, dup, err)); CHECK(ret);
        CHECK(find(o, std::string("icon") + '\0' + png + '\0') != std::string::npos);
    }
    // 7. AUD01-027: key names in other cases (exe, startdir, Icon) are still recognised
    {
        B lower = before;
        auto rename = [&](const std::string& from, const std::string& to) {
            size_t at = find(lower, std::string(1, '\1') + from + '\0' + old_exe);
            if (at == std::string::npos) at = find(lower, std::string(1, '\1') + from + '\0' + dir);
            CHECK(at != std::string::npos);
            if (at != std::string::npos) std::copy(to.begin(), to.end(), lower.begin() + at + 1);
        };
        rename("Exe", "exe"); rename("StartDir", "startdir"); rename("icon", "Icon");
        CHECK(za_steam_vdf_contains(lower, old_exe, err));
        B dupl; CHECK(za_steam_vdf_insert(lower, old_exe, dir, "Again", dupl, dup, err)); CHECK(dup); CHECK(dupl == lower);
        B o; CHECK(za_steam_vdf_retarget(lower, old_exe, new_exe, dir, o, ret, dup, err)); CHECK(ret);
        CHECK(za_steam_vdf_contains(o, new_exe, err));
        CHECK(find(o, std::string("Icon") + '\0' + new_exe + '\0') != std::string::npos);
    }
    // 8. AUD01-027: a start folder with an embedded NUL is refused by insert (as retarget already did)
    { B o{9}; CHECK(!za_steam_vdf_insert({}, new_exe, std::string("\"D:\\x\0y\"", 8), "MP4", o, dup, err)); CHECK(o == (B{9})); }
    if (!fails) std::printf("PASS: Steam shortcut retarget keeps appid/name/tags, is idempotent, refuses corrupt input, matches keys in any case\n");
    return fails ? 1 : 0;
}
'''
cxx = os.environ.get('CXX') or shutil.which('clang++') or shutil.which('g++')
if not cxx:
    sys.exit('no C++ compiler (set CXX)')
with tempfile.TemporaryDirectory() as tmp:
    t = Path(tmp)
    (t/'h.cpp').write_text(harness, encoding='ascii')
    exe = t/('h.exe' if os.name == 'nt' else 'h')
    subprocess.run([cxx, '-std=c++17', '-Wall', '-Wextra', '-Werror', '-I', str(root/'runtime'),
                    str(t/'h.cpp'), str(root/'runtime/steam_shortcut_vdf.cpp'), '-o', str(exe)], check=True)
    sys.exit(subprocess.run([str(exe)]).returncode)
