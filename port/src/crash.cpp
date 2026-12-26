/* A crash leaves crash.txt (what, where, and the guest thread's state) and crash.dmp in the working folder. */
#include "lair.h"
#include "host_input.h"
#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#pragma comment(lib, "dbghelp.lib")

extern "C" void ppu_report_guest_lrs(void);
extern "C" const char* g_last_hle_name;

static void where(FILE* f, const void* a)
{
    HMODULE m = NULL; char p[1024] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m);
    if (m) GetModuleFileNameA(m, p, sizeof p);
    const char* n = strrchr(p, '\\'); fprintf(f, "%s+0x%llX", n ? n + 1 : p, (unsigned long long)((const char*)a - (const char*)m));
}

/* The names come from Lair.pdb next to the exe, wherever the working folder is. */
void lair_symbols(void)
{
    static LONG done = 0; if (InterlockedExchange(&done, 1)) return;
    char p[1024] = ""; GetModuleFileNameA(NULL, p, sizeof p); if (char* s = strrchr(p, '\\')) *s = 0;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); SymInitialize(GetCurrentProcess(), p, TRUE);
}

static volatile LONG s_owner = 0;        /* the thread that writes the report; the others wait for the end */
static LONG WINAPI on_crash(EXCEPTION_POINTERS* ep)
{
    const LONG me = (LONG)GetCurrentThreadId(), was = InterlockedCompareExchange(&s_owner, me, 0);
    if (was == me) TerminateProcess(GetCurrentProcess(), 3);      /* the report itself failed: a game that stands still is worse than half a report */
    if (was) Sleep(INFINITE);
    lair_host_input_stop();      /* Windows gets its Sticky Keys shortcut back, whatever becomes of the report */
    FILE* outs[2] = { fopen("crash.txt", "w"), stderr };
    if (outs[0]) setvbuf(outs[0], NULL, _IONBF, 0);        /* what is written stays, even if the rest of the report fails */
    for (FILE* f : outs) {
        if (!f) continue;
        const EXCEPTION_RECORD* r = ep->ExceptionRecord;
        fprintf(f, "Lair crashed: code 0x%08lX at ", r->ExceptionCode); where(f, r->ExceptionAddress);
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
            const ULONG_PTR a = r->ExceptionInformation[1]; const uintptr_t b = (uintptr_t)vm_base;
            fprintf(f, ", %s 0x%llX", r->ExceptionInformation[0] ? "writing" : "reading", (unsigned long long)a);
            if (b && a >= b && a < b + 0x100010000ull) fprintf(f, " (guest 0x%08llX)", (unsigned long long)(a - b));
        }
        fprintf(f, "\nlast firmware call: %s\nstack:\n", g_last_hle_name ? g_last_hle_name : "-");
        CONTEXT c = *ep->ContextRecord; STACKFRAME64 s = {};
        s.AddrPC.Offset = c.Rip; s.AddrFrame.Offset = c.Rbp; s.AddrStack.Offset = c.Rsp;
        s.AddrPC.Mode = s.AddrFrame.Mode = s.AddrStack.Mode = AddrModeFlat;
        lair_symbols();
        for (int i = 0; i < 40 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &s, &c, NULL,
                                              SymFunctionTableAccess64, SymGetModuleBase64, NULL) && s.AddrPC.Offset; i++) {
            char b[sizeof(SYMBOL_INFO) + 256] = {}; SYMBOL_INFO* si = (SYMBOL_INFO*)b; si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
            DWORD64 d = 0; fprintf(f, "  "); where(f, (void*)s.AddrPC.Offset);
            if (SymFromAddr(GetCurrentProcess(), s.AddrPC.Offset, &d, si)) fprintf(f, "  %s+0x%llX", si->Name, (unsigned long long)d);
            fputc('\n', f);
        }
        fflush(f);
    }
    if (outs[0]) fclose(outs[0]);
    ppu_report_guest_lrs();
    HANDLE h = CreateFileA("crash.dmp", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mi = { GetCurrentThreadId(), ep, FALSE };
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), h, MiniDumpWithIndirectlyReferencedMemory, &mi, NULL, NULL);
        CloseHandle(h);
    }
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_EXECUTE_HANDLER;
}

void lair_crash_install(void)
{
    SetUnhandledExceptionFilter(on_crash);
    AddVectoredExceptionHandler(0, [](EXCEPTION_POINTERS* ep) -> LONG {        /* a stack overflow never reaches the filter in one piece */
        return ep->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW ? on_crash(ep) : EXCEPTION_CONTINUE_SEARCH; });
    ULONG g = 256 * 1024; SetThreadStackGuarantee(&g);
    signal(SIGABRT, [](int) { RaiseException(0xE0000001, 0, 0, NULL); });
}
