// SPDX-License-Identifier: MIT
//
// Copyright (c) 2026 MP4ReCOMP Contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to
// deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
// sell copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
// FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
// IN THE SOFTWARE.
//
// Provenance: written clean-room on 2026-12-21 from a linker's list of
// undefined MSVC symbol names plus Microsoft's public documentation
// (/GS buffer security check, __fastfail, x64 exception handling and
// UNWIND_INFO, C++11 thread-safe local statics, MSVC name decoration) and
// general knowledge. No existing implementation (Microsoft CRT, Wine,
// ReactOS, MinGW-w64 CRT, LLVM compiler-rt or any game project) was copied
// or consulted, and no binary was disassembled. See PROVENANCE.md.
//
// ---------------------------------------------------------------------------
// Purpose
// ---------------------------------------------------------------------------
// A Windows x86_64 DLL is built with llvm-mingw (clang++, lld, libc++, UCRT)
// and statically links a third-party static library compiled by MSVC with
// /MT. That library refers to a handful of MSVC runtime symbols that the
// mingw runtime does not define. This file defines exactly those symbols:
//
//   __security_cookie, __security_check_cookie        (/GS)
//   __GSHandlerCheck, __GSHandlerCheck_EH              (/GS + x64 SEH)
//   _Init_thread_epoch, _Init_thread_header/_footer    ("magic statics")
//   _fltused                                           (floating-point marker)
//   ??2@YAPEAX_K@Z, ??3@YAXPEAX@Z, ??3@YAXPEAX_K@Z     (MSVC new / delete)
//   ?_Xbad_alloc@std@@YAXXZ, ?_Xlength_error@std@@YAXPEBD@Z
//
// On x64, MSVC C-linkage symbols carry no leading underscore, so the C names
// above are used verbatim. C++ (MSVC-decorated) names are bound with clang's
// asm-label extension: `decl __asm__("decorated-name")`. On this target clang
// adds no global prefix, so the label is the exact COFF symbol name.
//
// Build: compile with clang/clang++ for x86_64-w64-mingw32 (llvm-mingw).
// Do not compile with GCC: GCC's mingw target implements __thread through
// emulated TLS, which would rename _Init_thread_epoch to an __emutls_v.*
// control object that MSVC-compiled code cannot read (see section 3).
// ---------------------------------------------------------------------------

#if !defined(_WIN64) || !defined(__x86_64__)
#error "msvc_rt_shim.cpp supports Windows x86_64 only"
#endif
#if !defined(__clang__)
#error "msvc_rt_shim.cpp must be built with clang (native TLS is required for _Init_thread_epoch)"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// ---------------------------------------------------------------------------
// 0. Fatal-exit helper
// ---------------------------------------------------------------------------
// __fastfail is documented as terminating the process immediately, without
// running handlers, and on x64 is raised with `int 0x29` and the failure code
// in ECX. Codes used here (public winnt.h values):
//   2 = FAST_FAIL_STACK_COOKIE_CHECK_FAILURE
//   7 = FAST_FAIL_FATAL_APP_EXIT
// The instruction is written out directly so this file does not depend on
// whether a given mingw-w64 header set provides the __fastfail intrinsic.

namespace {

enum : unsigned {
    kFastFailStackCookie = 2u,
    kFastFailFatalAppExit = 7u,
};

[[noreturn]] __attribute__((noinline)) void shim_fastfail(unsigned code)
{
    __asm__ volatile("int $0x29" : : "c"(code) : "memory");
    __builtin_unreachable();
}

[[noreturn]] __attribute__((noinline, cold)) void shim_fatal(const char* what, const char* detail)
{
    // Short, best-effort diagnostics. Nothing here may throw or allocate
    // (this may be reached from an out-of-memory path).
    const bool has_detail = detail && *detail;
    fputs("msvc_rt_shim: fatal: ", stderr);
    fputs(what, stderr);
    if (has_detail) {
        fputs(": ", stderr);
        fputs(detail, stderr);
    }
    fputs("\n", stderr);
    fflush(stderr);
    OutputDebugStringA("msvc_rt_shim: fatal: ");
    OutputDebugStringA(what);
    if (has_detail) {
        OutputDebugStringA(": ");
        OutputDebugStringA(detail);
    }
    OutputDebugStringA("\n");
    shim_fastfail(kFastFailFatalAppExit);
}

} // namespace

extern "C" {

// ---------------------------------------------------------------------------
// 1. /GS: __security_cookie and __security_check_cookie
// ---------------------------------------------------------------------------
// Public behaviour (/GS documentation): a function protected by /GS stores a
// copy of the global __security_cookie, XORed with its stack pointer, in its
// frame on entry. Before returning it recomputes the value and calls
// __security_check_cookie(value). If the value no longer matches the global
// cookie, the stack is presumed corrupt and the process must end at once,
// without running any more code from the damaged frame.
//
// The cookie is ordinary writable data referenced RIP-relative by MSVC code
// (not through __imp_), so it is a plain external definition here.
//
// Initial value: any nonzero constant works for correctness. It is replaced
// with a per-process value by shim_init_security_cookie() below.
uintptr_t __security_cookie = (uintptr_t)0x5D3A1C7E00004B29ull;

// Register-preservation requirement: in MSVC code the cookie check sits in
// the epilogue, after the function's return value is already in RAX (or
// XMM0). The caller therefore cannot be assumed to treat the call as an
// ordinary clobbering call. To be safe, the success path below touches only
// the flags: it compares RCX with the global cookie and returns. A normal C
// function body would be free to clobber RAX/XMM0 and is avoided for that
// reason. The failure path never returns, so it may clobber anything.
//
// The function is naked (no prologue/epilogue, no stack use), which makes it
// a leaf function under the x64 ABI; leaf functions need no unwind data.
__attribute__((naked, used)) void __security_check_cookie(uintptr_t /*cookie*/)
{
    __asm__ volatile(
        "cmpq __security_cookie(%rip), %rcx\n\t"
        "jne 1f\n\t"
        "ret\n"
        "1:\n\t"
        "movl $2, %ecx\n\t" // FAST_FAIL_STACK_COOKIE_CHECK_FAILURE
        "int $0x29\n\t"
        "ud2\n\t");
}

} // extern "C"

namespace {

// Pick a per-process cookie before the DLL's other static initialisers run.
//
// Safety argument for changing the cookie at run time: a frame checks the
// value it saved against the *current* global, so the global may only change
// while no /GS-protected MSVC frame is live. This constructor runs during
// DLL load (priority 101, ahead of default-priority constructors), from the
// mingw startup code, not from inside any MSVC function, and before the DLL
// has handed out any entry points. If an MSVC static initialiser of the
// library happens to be ordered before it, that initialiser has already
// returned (its check used the old value consistently) before we get here.
//
// The entropy is not cryptographic: it mixes time, IDs and ASLR'd addresses,
// which is enough to make the value differ per process and per load address.
// Bit 63..48 are cleared so the value can never look like a canonical
// pointer when stored on the stack (defence-in-depth only; not required).
__attribute__((constructor(101))) void shim_init_security_cookie()
{
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    volatile int stack_probe = 0;

    uint64_t v = 0x9E3779B97F4A7C15ull;
    auto mix = [&v](uint64_t x) {
        v ^= x + 0x9E3779B97F4A7C15ull + (v << 6) + (v >> 2);
        v *= 0xBF58476D1CE4E5B9ull;
        v ^= v >> 31;
    };
    mix((uint64_t)qpc.QuadPart);
    mix(((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
    mix((uint64_t)GetCurrentProcessId());
    mix((uint64_t)GetCurrentThreadId());
    mix((uint64_t)GetTickCount64());
    mix((uint64_t)(uintptr_t)&stack_probe);
    mix((uint64_t)(uintptr_t)&__security_cookie);

    v &= 0x0000FFFFFFFFFFFFull;
    if (v == 0 || v == __security_cookie)
        v ^= 0x00002E5C8A17D3F1ull;
    __security_cookie = (uintptr_t)v;
}

} // namespace

// ---------------------------------------------------------------------------
// 2. /GS exception-dispatch handlers: __GSHandlerCheck, __GSHandlerCheck_EH
// ---------------------------------------------------------------------------
// Public description: under x64 SEH, each function with an exception handler
// names a "language-specific handler" in its UNWIND_INFO; the OS dispatcher
// calls it as
//   EXCEPTION_DISPOSITION handler(EXCEPTION_RECORD*, void* EstablisherFrame,
//                                 CONTEXT*, DISPATCHER_CONTEXT*)
// during both the search and the unwind passes. For /GS functions MSVC names
// __GSHandlerCheck (no C++ EH in the frame) or __GSHandlerCheck_EH (frame
// also has C++ EH). Their documented purpose is to verify the frame's GS
// cookie before the dispatcher trusts that frame, and (for _EH) then to do
// the normal C++ frame handling.
//
// What is NOT publicly documented is the exact layout of the GS-specific
// handler data (where in the frame the cookie lives, alignment adjustments).
// Guessing it would risk false positives that kill a healthy process, so
// this shim does not re-verify the cookie during dispatch. Consequences:
//   * Normal returns are still fully protected by __security_check_cookie.
//   * A frame whose cookie was smashed *and* which is then traversed by an
//     exception is not detected at dispatch time. This is a loss of
//     hardening only on that path, never a source of incorrect behaviour.
//
// __GSHandlerCheck: the frame has no handler of its own beyond the GS check,
// so after the (skipped) check the only correct answer is "keep searching".
//
// __GSHandlerCheck_EH: forward the call unchanged to __CxxFrameHandler3,
// which the link already resolves from the UCRT/vcruntime import.
// ASSUMPTION (not verifiable from public docs alone): the handler data for a
// GS+EH frame begins with the same data __CxxFrameHandler3 expects for a
// plain EH frame (the C++ function-info reference), with the GS data after
// it. If that is wrong, C++ try/catch inside the MSVC library would misbehave
// during an exception. The library is not expected to throw; see the
// PROVENANCE.md "open risks" for how the run test would expose this.

extern "C" {

EXCEPTION_DISPOSITION __CxxFrameHandler3(EXCEPTION_RECORD* ExceptionRecord, void* EstablisherFrame,
                                         CONTEXT* ContextRecord,
                                         DISPATCHER_CONTEXT* DispatcherContext);

EXCEPTION_DISPOSITION __GSHandlerCheck(EXCEPTION_RECORD* /*ExceptionRecord*/,
                                       void* /*EstablisherFrame*/, CONTEXT* /*ContextRecord*/,
                                       DISPATCHER_CONTEXT* /*DispatcherContext*/)
{
    return ExceptionContinueSearch;
}

EXCEPTION_DISPOSITION __GSHandlerCheck_EH(EXCEPTION_RECORD* ExceptionRecord,
                                          void* EstablisherFrame, CONTEXT* ContextRecord,
                                          DISPATCHER_CONTEXT* DispatcherContext)
{
    return __CxxFrameHandler3(ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext);
}

// ---------------------------------------------------------------------------
// 3. Thread-safe local statics ("magic statics")
// ---------------------------------------------------------------------------
// Contract (as publicly described for MSVC's C++11 thread-safe statics):
// every function-local static with dynamic initialisation has a guard int.
//   0                 uninitialised
//   -1                initialisation in progress on some thread
//   other (epoch)     done; holds the global epoch at completion time
// The global epoch starts at INT_MIN and increases by one per completed
// initialisation. Each thread keeps its own copy, _Init_thread_epoch, of the
// epoch it last synchronised with. Compiler-generated code does, roughly:
//
//   if (guard > _Init_thread_epoch) {          // not known-done here
//       _Init_thread_header(&guard);
//       if (guard == -1) {                     // this thread must init
//           construct the object;
//           _Init_thread_footer(&guard);
//       }
//   }
//
// Epoch values start at INT_MIN and stay far below -1 (reaching -1 would
// need about 2^31 completed initialisations), so guards that are 0 or -1 are
// always greater than any thread's epoch and take the slow path, while a
// guard finished before this thread's last synchronisation compares <= its
// epoch and takes the fast path with no locking.
//
// _Init_thread_header(int* guard):
//   - if *guard == 0: claim it (*guard = -1) and return; the caller runs the
//     initialiser and then calls the footer.
//   - while *guard == -1: block until the initialising thread finishes.
//   - otherwise it is done: refresh this thread's epoch and return, leaving
//     *guard at its epoch value, so the caller skips the initialiser.
// _Init_thread_footer(int* guard):
//   - bump the global epoch, store it in *guard, refresh this thread's
//     epoch, and wake every waiter.
//
// One process-wide SRWLOCK + CONDITION_VARIABLE pair (both statically
// initialisable to zero, Vista+) protects all guards. Contention is limited
// to first-time initialisation, so a single lock is adequate.
//
// _Init_thread_abort (used when an initialiser throws) is not provided: it
// is not in the undefined-symbol list. If the library ever needs it the link
// will fail loudly rather than misbehave.
//
// TLS visibility of _Init_thread_epoch to MSVC code:
// MSVC-compiled code reads a __declspec(thread) variable as
//   block = TEB->ThreadLocalStoragePointer[_tls_index];
//   value = *(int*)(block + SECREL(_Init_thread_epoch));
// where SECREL is the variable's offset from the start of the image's .tls
// output section, and the loader builds each thread's block by copying
// IMAGE_TLS_DIRECTORY.StartAddressOfRawData..EndAddressOfRawData.
// clang for x86_64-w64-mingw32 uses this same native TLS model (not emutls)
// for __thread, so clang-compiled and MSVC-compiled accesses are identical,
// provided that (a) lld places the variable in the .tls output section, and
// (b) the mingw runtime's TLS directory starts its raw data exactly at the
// start of that section (otherwise every SECREL offset would be shifted).
// DOUBT: (b) is a property of the mingw startup objects and lld section
// ordering that cannot be proven from this file. It is checked at run time
// by msvc_rt_shim_tls_layout_ok() below, and statically by comparing
// `llvm-readobj --coff-tls-directory` (StartAddressOfRawData) with the .tls
// section address from `llvm-readobj --sections` on the linked DLL. A
// mismatch would show up as statics being re-initialised or a thread hanging
// in _Init_thread_header, or as wrong data read on every MSVC TLS access.

__thread int _Init_thread_epoch = INT_MIN;

} // extern "C"

namespace {

SRWLOCK g_init_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_init_cv = CONDITION_VARIABLE_INIT;
int g_init_epoch = INT_MIN; // protected by g_init_lock

constexpr int kGuardUninitialised = 0;
constexpr int kGuardInProgress = -1;

} // namespace

extern "C" {

void _Init_thread_header(int* guard)
{
    AcquireSRWLockExclusive(&g_init_lock);
    for (;;) {
        const int state = *(volatile int*)guard;
        if (state == kGuardUninitialised) {
            *(volatile int*)guard = kGuardInProgress;
            break; // caller initialises, then calls the footer
        }
        if (state == kGuardInProgress) {
            SleepConditionVariableSRW(&g_init_cv, &g_init_lock, INFINITE, 0);
            continue; // re-examine after wake (also handles spurious wakeups)
        }
        // Done by some thread: catch this thread up with the global epoch.
        _Init_thread_epoch = g_init_epoch;
        break;
    }
    ReleaseSRWLockExclusive(&g_init_lock);
}

void _Init_thread_footer(int* guard)
{
    AcquireSRWLockExclusive(&g_init_lock);
    const int epoch = ++g_init_epoch;
    *(volatile int*)guard = epoch;
    _Init_thread_epoch = epoch;
    ReleaseSRWLockExclusive(&g_init_lock);
    WakeAllConditionVariable(&g_init_cv);
}

// ---------------------------------------------------------------------------
// 4. _fltused
// ---------------------------------------------------------------------------
// MSVC objects that use floating point reference _fltused so the linker pulls
// in the CRT's floating-point support. It is only a link-time marker; its
// value is never meaningfully read. A plain external int definition
// satisfies it. The UCRT already provides floating-point formatting.
int _fltused = 1;

// ---------------------------------------------------------------------------
// 5. Run-time check of the TLS layout assumption (optional to call)
// ---------------------------------------------------------------------------
// Returns 1 when this DLL's TLS directory begins exactly at the start of the
// section that holds it and _Init_thread_epoch lies inside the TLS block, so
// MSVC SECREL-based accesses agree with clang's. Returns 0 otherwise. The
// host can call it once at start-up (e.g. before enabling the feature that
// uses the MSVC library) and refuse to proceed on 0.
//
// TEB->ThreadLocalStoragePointer is at offset 0x58 on x64 (public TEB
// layout); _tls_index and __ImageBase are provided by the mingw runtime/lld.
extern IMAGE_DOS_HEADER __ImageBase;
extern ULONG _tls_index;

int msvc_rt_shim_tls_layout_ok(void)
{
    const unsigned char* base = (const unsigned char*)&__ImageBase;
    const IMAGE_DOS_HEADER* dos = &__ImageBase;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_TLS)
        return 0;
    const IMAGE_DATA_DIRECTORY* dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (dd->VirtualAddress == 0)
        return 0;
    const IMAGE_TLS_DIRECTORY64* tls = (const IMAGE_TLS_DIRECTORY64*)(base + dd->VirtualAddress);
    const uintptr_t raw_start = (uintptr_t)tls->StartAddressOfRawData;
    const uintptr_t raw_end = (uintptr_t)tls->EndAddressOfRawData;
    if (raw_end < raw_start)
        return 0;

    // (a) the template must start at the very beginning of its section.
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    int found = 0;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        const uintptr_t lo = (uintptr_t)base + sec->VirtualAddress;
        const DWORD span = sec->Misc.VirtualSize > sec->SizeOfRawData ? sec->Misc.VirtualSize
                                                                       : sec->SizeOfRawData;
        if (raw_start >= lo && raw_start < lo + span) {
            if (raw_start != lo)
                return 0;
            found = 1;
            break;
        }
    }
    if (!found)
        return 0;

    // (b) this thread's copy of _Init_thread_epoch lies inside its TLS block.
    void** tls_array = *(void***)((const unsigned char*)NtCurrentTeb() + 0x58);
    if (!tls_array)
        return 0;
    const unsigned char* block = (const unsigned char*)tls_array[_tls_index];
    const unsigned char* var = (const unsigned char*)&_Init_thread_epoch;
    const uintptr_t block_size = (raw_end - raw_start) + tls->SizeOfZeroFill;
    if (!block || var < block || (uintptr_t)(var - block) + sizeof(int) > block_size)
        return 0;
    return 1;
}

} // extern "C"

// ---------------------------------------------------------------------------
// 6. MSVC operator new / operator delete
// ---------------------------------------------------------------------------
// Decorated names (MSVC x64):
//   ??2@YAPEAX_K@Z   void* __cdecl operator new(size_t)
//   ??3@YAXPEAX@Z    void  __cdecl operator delete(void*)
//   ??3@YAXPEAX_K@Z  void  __cdecl operator delete(void*, size_t)
// These names do not collide with libc++'s Itanium-mangled operators
// (_Znwy, _ZdlPv, ...), so the two allocator families coexist.
//
// Standard semantics would throw std::bad_alloc on failure. An MSVC C++
// exception cannot be raised or caught across the libc++ boundary here, and
// calling libc++'s new-handler could throw a libc++ exception through MSVC
// frames, so failure is reported and the process terminated instead.
// new(0) must return a unique non-null pointer, hence the size bump.
// Allocations come from the UCRT heap (malloc/free), so memory allocated by
// this new must only be released by this delete, which is how MSVC code
// pairs them.

// The C++-level names below are arbitrary; the asm labels set the COFF names.
void* msvc_shim_operator_new(size_t size) __asm__("??2@YAPEAX_K@Z");
void msvc_shim_operator_delete(void* p) __asm__("??3@YAXPEAX@Z");
void msvc_shim_operator_delete_sized(void* p, size_t size) __asm__("??3@YAXPEAX_K@Z");

void* msvc_shim_operator_new(size_t size)
{
    void* p = malloc(size != 0 ? size : 1);
    if (!p)
        shim_fatal("operator new: out of memory (MSVC std::bad_alloc cannot be thrown here)",
                   nullptr);
    return p;
}

void msvc_shim_operator_delete(void* p)
{
    free(p);
}

void msvc_shim_operator_delete_sized(void* p, size_t /*size*/)
{
    free(p);
}

// ---------------------------------------------------------------------------
// 7. std::_Xbad_alloc / std::_Xlength_error
// ---------------------------------------------------------------------------
// In MSVC's standard library these helpers throw std::bad_alloc and
// std::length_error respectively (they are called e.g. when a container size
// would overflow). As above, MSVC exceptions cannot cross into libc++ here,
// so they log a short message to stderr and terminate with __fastfail. They
// are not expected to be reached in normal use of the library.
//
//   ?_Xbad_alloc@std@@YAXXZ           void __cdecl std::_Xbad_alloc(void)
//   ?_Xlength_error@std@@YAXPEBD@Z    void __cdecl std::_Xlength_error(const char*)

[[noreturn]] void msvc_shim_Xbad_alloc() __asm__("?_Xbad_alloc@std@@YAXXZ");
[[noreturn]] void msvc_shim_Xlength_error(const char* msg) __asm__("?_Xlength_error@std@@YAXPEBD@Z");

void msvc_shim_Xbad_alloc()
{
    shim_fatal("MSVC std::_Xbad_alloc (allocation failure inside MSVC-compiled code)", nullptr);
}

void msvc_shim_Xlength_error(const char* msg)
{
    shim_fatal("MSVC std::_Xlength_error (length_error inside MSVC-compiled code)", msg);
}
