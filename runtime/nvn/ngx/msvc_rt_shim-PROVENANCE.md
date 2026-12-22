# Provenance: `msvc_rt_shim.cpp`

Date: 2026-12-21
Licence: MIT, "Copyright (c) 2026 MP4ReCOMP Contributors"
Author: Claude (Opus 5.5), working as a clean-room author for REL-01C.

## Purpose

This file supplies the MSVC C/C++ runtime symbols that are left undefined when a Windows x86_64 DLL is built with llvm-mingw (clang++, lld, libc++, UCRT) and statically links a third-party static library compiled by MSVC with `/MT`. It replaces the earlier prototype shim from run 288, which must not be used or consulted.

## Inputs used

1. **The undefined-symbol list in the task brief.** It gave 12 MSVC x64 symbol names and their C signatures (listed in the table below). The brief also said that `__CxxFrameHandler3` already resolves from the UCRT import.
2. **Microsoft's public documentation and widely published behaviour:**
   - The `/GS` buffer security check: the global cookie, a frame copy XORed with RSP, the epilogue call to `__security_check_cookie`, and immediate termination on mismatch.
   - `__fastfail`: `int 0x29` on x64 with the code in ECX, `FAST_FAIL_STACK_COOKIE_CHECK_FAILURE` = 2 and `FAST_FAIL_FATAL_APP_EXIT` = 7.
   - x64 exception handling: the `UNWIND_INFO` language-specific handler and its signature `(EXCEPTION_RECORD*, void*, CONTEXT*, DISPATCHER_CONTEXT*)`, `ExceptionContinueSearch`, and leaf functions needing no unwind data.
   - The contract for C++11 thread-safe local statics ("magic statics"): a guard int that is 0 (uninitialised), -1 (in progress) or holds the epoch (done); a global epoch that starts at `INT_MIN` and goes up by one per completed initialisation; a thread-local `_Init_thread_epoch`; and the fast-path comparison `guard > _Init_thread_epoch`.
   - MSVC name decoration for `operator new`, `operator delete` and `std::` free functions, as given in the brief.
   - The PE/COFF format: `IMAGE_TLS_DIRECTORY64`, section headers, SECREL relocations, `_tls_index`, and `TEB->ThreadLocalStoragePointer` at `gs:[0x58]`.
3. **General knowledge** of the Win32 APIs used: SRWLOCK, CONDITION_VARIABLE, QueryPerformanceCounter and similar.
4. **Verification of the shim's own output only.** I compiled the new file and ran `llvm-nm`, `llvm-objdump` and `llvm-readobj` on its object and on a throwaway probe DLL. The probe linked only this file, a two-line driver and the stock Ubuntu mingw-w64 runtime.

## Not used

- No existing implementation was copied or consulted: not the Microsoft CRT/vcruntime sources, Wine, ReactOS, the MinGW-w64 CRT sources, LLVM compiler-rt, any game project such as Longshot, or the run-288 prototype shim.
- Nothing was disassembled except this file's own compiler output. No NVIDIA or MSVC binary or library was opened.
- Nothing was downloaded except the Ubuntu `mingw-w64` packages installed with apt (the compiler and headers, used as a toolchain only).
- No file under `/mnt/user-data` or `/mnt/project-files` was read, apart from this output folder.

## Symbol table

| # | MSVC symbol | Kind | How it is satisfied |
|---|---|---|---|
| 1 | `__security_cookie` | data, `uintptr_t` | A writable external definition with a nonzero constant default. A priority-101 constructor replaces it with a per-process value made from time, IDs and ASLR addresses. This is not cryptographic. Bits 63..48 are cleared. |
| 2 | `__security_check_cookie` | function `(uintptr_t)` | A naked leaf function: `cmp rcx, [__security_cookie]`, then `ret` if they match. If they don't, it runs `__fastfail(2)` (`int 0x29`). The success path preserves every register except the flags, because MSVC epilogues call it after RAX/XMM0 already hold the return value. |
| 3 | `__GSHandlerCheck` | x64 language handler | Returns `ExceptionContinueSearch`. It does not re-check the cookie during dispatch, because the layout of the GS handler data is not publicly documented (see the risks below). |
| 4 | `__GSHandlerCheck_EH` | x64 language handler | Forwards all four arguments unchanged to `__CxxFrameHandler3` (UCRT import) and does not re-check the cookie. |
| 5 | `_Init_thread_epoch` | `__thread int` | Native TLS (`.tls$`), initialised to `INT_MIN`, external C name. |
| 6 | `_Init_thread_header` | `void(int*)` | Takes a process-wide SRWLOCK. If the guard is 0 it sets it to -1 and returns, and the caller runs the initialiser. If the guard is -1 it waits on the condition variable. If the guard is done it copies the global epoch to this thread's epoch and leaves the guard unchanged. |
| 7 | `_Init_thread_footer` | `void(int*)` | Under the lock it runs `++global_epoch`, then sets the guard and this thread's epoch to the new value. It then wakes all waiters. |
| 8 | `_fltused` | `int` data | A plain external definition with value 1. The value is a marker only. |
| 9 | `??2@YAPEAX_K@Z` | `operator new(size_t)` | Calls `malloc(size ? size : 1)`. On failure it logs to stderr and runs `__fastfail(7)`, because it cannot throw. |
| 10 | `??3@YAXPEAX@Z` | `operator delete(void*)` | `free`. |
| 10b | `??3@YAXPEAX_K@Z` | sized `operator delete` | `free`. Harmless if unused. |
| 11 | `?_Xbad_alloc@std@@YAXXZ` | `std::_Xbad_alloc()` | Logs to stderr and OutputDebugString, then `__fastfail(7)`. Marked `[[noreturn]]`. |
| 12 | `?_Xlength_error@std@@YAXPEBD@Z` | `std::_Xlength_error(const char*)` | Same as #11, and the log includes the message argument. |
| extra | `msvc_rt_shim_tls_layout_ok` | `int(void)` | An optional runtime self-check of the TLS layout assumption. It returns 1 if the layout is correct. |

The MSVC-decorated names are bound with clang asm labels (`__asm__("??2@YAPEAX_K@Z")`). The C names carry no leading underscore, as x64 requires.

## Build check (2026-12-21, in the container)

- Toolchain: Ubuntu clang 18.1.3, `--target=x86_64-w64-mingw32`, with mingw-w64 headers and CRT from apt (`mingw-w64-x86-64-dev` and `g++-mingw-w64-x86-64-posix` 13.2). This is not llvm-mingw itself.
- Both `-fsyntax-only` and `-c -O2 -Wall -Wextra -Werror` succeeded with no warnings.
- `llvm-nm` shows every required symbol defined with its exact name. Both `__security_cookie` and `_fltused` are `D`, and `_Init_thread_epoch` is `D` in section `.tls$`.
- The disassembly of the shim's own `_Init_thread_footer` shows clang's TLS access to be `_tls_index` → `gs:[0x58]` → `[block + SECREL(_Init_thread_epoch)]`, the same model that MSVC code uses.
- I linked a trial probe DLL with lld (`-lucrt`, since the stock sysroot defaults to msvcrt). It gave TLS directory `StartAddressOfRawData` = 0x180008000, which is ImageBase 0x180000000 + the `.tls` section VA 0x8000. The template therefore starts exactly at the section start. `_Init_thread_epoch` sits at SECREL 8, between the runtime's `_tls_start` and `_tls_end`. Only the `dllexport`ed probe function was exported.
- There was no run test, because Wine is not available in the container.

## Open risks for the link/run test

1. **TLS layout under llvm-mingw.** It was verified only with Ubuntu's mingw-w64 CRT. Recheck the real DLL: `llvm-readobj --coff-tls-directory` StartAddressOfRawData must equal ImageBase + `.tls` VirtualAddress (from `llvm-readobj --sections`), and `msvc_rt_shim_tls_layout_ok()` must return 1 at runtime. If the layout is wrong, the symptoms are statics being initialised twice, a thread hanging in `_Init_thread_header`, or the MSVC library's own `thread_local` data getting corrupted.
2. **`/GS` register contract.** The design assumes that the MSVC caller needs RAX/XMM0 preserved across `__security_check_cookie`, and the shim preserves all of them. If a library function returned garbage, the cause would be elsewhere.
3. **The `__GSHandlerCheck_EH` handler-data assumption.** It assumes that `__CxxFrameHandler3` can read the GS+EH handler data as if it were plain EH data, with the function-info reference first. This matters only if a C++ exception is thrown inside the MSVC library. The library has no undefined `_CxxThrowException`, so it apparently never throws. A test that forces an exception path would expose a problem as a crash in `__CxxFrameHandler3`.
4. **No GS check during exception dispatch.** This loses hardening only on that path, and it is documented in the source.
5. **Cookie randomisation timing.** The cookie is changed in a `.ctors` priority-101 constructor. That is safe as long as no `/GS` MSVC frame is live at that moment, which is the case during DLL load. If the run test ever showed `__fastfail` code 2 (`0xC0000409` with subcode 2) during start-up, remove the constructor and keep the constant.
6. **MSVC static initialisers.** The library's `.CRT$XCU` initialisers need the mingw startup code to run them. This is not part of this shim, but the run test should confirm that the library's globals are constructed.
7. **Duplicate definitions.** If a future mingw CRT or llvm-mingw release starts providing `__security_cookie`, `__security_check_cookie` or `_fltused`, the link will report duplicates. Drop the duplicated definitions from the shim if that happens.
8. **Missing `_Init_thread_abort`.** It is not provided because it is not in the list. If it is ever needed, the link fails loudly.
9. **Exports.** If the DLL has no `__declspec(dllexport)` or `.def` file, lld auto-exports every symbol, these included. The project already uses explicit exports, so this should not happen, but check `llvm-readobj --coff-exports`.
10. **GCC is rejected on purpose** with `#error`, because GCC's mingw `__thread` uses emutls, which MSVC code cannot read.
