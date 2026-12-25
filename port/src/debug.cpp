/* Developer tools, in LAIR_DEV builds only.
 *   LAIR_DUMP=<seconds>:<file>   write every committed page of the guest's memory (read it with scripts/gmem.py)
 *   LAIR_DUMP=stall:<file>       the same once no frame was shown for 8 seconds (after the first 60), then exit
 *   LAIR_EXIT=<seconds>          end the program by itself
 *   LAIR_STACKS_REQ=<file>       when the file appears, print the call stack of every thread (a stall prints them too);
 *                                if it holds "p SECONDS", sample them that long instead: prof.txt says where each thread
 *                                spends its time and what the main ones do one after the other
 *   LAIR_WATCH_REQ=<file>        when the file appears with "LO HI" (hex guest addresses), report every function that
 *                                reads or writes that range, once each with its callers; "off" stops and prints totals */
#ifdef LAIR_DEV
#include "lair.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

extern "C" void spu_dump_states(const char* ls_prefix);

static void dump(const char* path)
{
    spu_dump_states(path);
    FILE* f = fopen(path, "wb"); if (!f) return;
    unsigned long long total = 0;
    for (uint64_t a = 0; a < 0x100000000ull;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(vm_base + a, &mi, sizeof mi)) break;
        uint64_t n = (uint64_t)mi.RegionSize; if (a + n > 0x100000000ull) n = 0x100000000ull - a;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            const uint64_t h[2] = { a, n }; fwrite(h, 8, 2, f);
            fwrite(vm_base + a, 1, (size_t)n, f); total += n;
        }
        a += n;
    }
    fclose(f);
    fprintf(stderr, "[lair] guest memory written to %s (%llu MB)\n", path, total >> 20);
}
static std::string sym_of(DWORD64 a)
{
    char b[sizeof(SYMBOL_INFO) + 256] = {}; SYMBOL_INFO* si = (SYMBOL_INFO*)b; si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255; DWORD64 d = 0;
    if (!SymFromAddr(GetCurrentProcess(), a, &d, si)) { snprintf(b, sizeof b, "%llX", (unsigned long long)a); return b; }
    char o[320]; snprintf(o, sizeof o, "%s+%llX", si->Name, (unsigned long long)d); return o;
}
/* Each thread is stopped only while its return addresses are collected; names are looked up afterwards. */
static void dump_stacks(void)
{
    lair_symbols();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 te = {}; te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID); if (!h) continue;
        DWORD64 pc[64]; int n = 0; CONTEXT c = {}; c.ContextFlags = CONTEXT_FULL;
        SuspendThread(h);
        if (GetThreadContext(h, &c))
            while (n < 64 && c.Rip > 0xFFFF) {
                pc[n++] = c.Rip; DWORD64 base; PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, NULL);
                if (f) { void* hd; DWORD64 ef; RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &hd, &ef, NULL); }
                else { SIZE_T got; DWORD64 r = 0; if (!ReadProcessMemory(GetCurrentProcess(), (void*)c.Rsp, &r, 8, &got)) break; c.Rip = r; c.Rsp += 8; }
            }
        ResumeThread(h);
        PWSTR tn = NULL; GetThreadDescription(h, &tn);
        fprintf(stderr, "[stack] %lu %ls:", te.th32ThreadID, tn && *tn ? tn : L"-"); if (tn) LocalFree(tn);
        for (int i = 0; i < n; i++) fprintf(stderr, " %s", sym_of(pc[i]).c_str());
        fputc('\n', stderr); CloseHandle(h);
    }
    CloseHandle(snap); fprintf(stderr, "[stack] end\n");
}
static void profile(double seconds)
{
    struct Thread { DWORD id; HANDLE h; std::string name; std::vector<std::pair<float, int>> line; };
    lair_symbols();
    std::vector<Thread> ts; HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 te = {}; te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID); if (!h) continue;
        PWSTR tn = NULL; GetThreadDescription(h, &tn); char b[64]; snprintf(b, sizeof b, "%ls", tn && *tn ? tn : L"-"); if (tn) LocalFree(tn);
        ts.push_back({ te.th32ThreadID, h, b, {} });
    }
    CloseHandle(snap);
    std::map<std::vector<DWORD64>, int> ids; std::vector<const std::vector<DWORD64>*> chains;
    LARGE_INTEGER f, t0, q; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); timeBeginPeriod(1);
    for (double t = 0; t < seconds; Sleep(1)) {
        for (auto& th : ts) {
            DWORD64 pc[40]; int n = 0; CONTEXT c = {}; c.ContextFlags = CONTEXT_FULL;
            if (SuspendThread(th.h) == (DWORD)-1) continue;
            QueryPerformanceCounter(&q); t = (double)(q.QuadPart - t0.QuadPart) / (double)f.QuadPart;
            if (GetThreadContext(th.h, &c))
                while (n < 40 && c.Rip > 0xFFFF) {
                    pc[n++] = c.Rip; DWORD64 base; PRUNTIME_FUNCTION e = RtlLookupFunctionEntry(c.Rip, &base, NULL);
                    if (e) { void* hd; DWORD64 ef; RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, e, &c, &hd, &ef, NULL); }
                    else { SIZE_T got; DWORD64 r = 0; if (!ReadProcessMemory(GetCurrentProcess(), (void*)c.Rsp, &r, 8, &got)) break; c.Rip = r; c.Rsp += 8; }
                }
            ResumeThread(th.h);
            if (n) pc[0] &= ~0xFFull;                                       /* busy code: do not tell every instruction apart */
            const auto it = ids.emplace(std::vector<DWORD64>(pc, pc + n), (int)ids.size()).first;
            if ((int)chains.size() < (int)ids.size()) chains.push_back(&it->first);
            th.line.push_back({ (float)(t * 1000), it->second });
        }
    }
    timeEndPeriod(1);
    std::map<std::string, int> names; std::vector<std::string> text; std::vector<int> of;        /* chains that read the same are one */
    for (const auto* c : chains) {
        std::string k; int shown = 0;
        for (size_t i = 0; i < c->size() && shown < 12; i++) {
            std::string s = sym_of(i ? (*c)[i] : (*c)[i] | 0x80); s.resize(s.find('+') == std::string::npos ? s.size() : s.find('+'));
            if (s == "BaseThreadInitThunk" || s == "RtlUserThreadStart" || s.rfind("Rtl", 0) == 0) continue;
            if (!k.empty()) k += ' '; k += s; shown++;
        }
        const auto it = names.emplace(k, (int)names.size()).first; if (text.size() < names.size()) text.push_back(k); of.push_back(it->second);
    }
    FILE* o = fopen("prof.txt", "w"); if (!o) return;
    for (auto& th : ts) {
        std::map<int, int> n; for (auto& s : th.line) n[of[s.second]]++;
        std::vector<std::pair<int, int>> r; for (auto& e : n) r.push_back({ e.second, e.first }); std::sort(r.rbegin(), r.rend());
        fprintf(o, "== %lu %s\n", th.id, th.name.c_str());
        for (size_t i = 0; i < r.size() && i < 14; i++) fprintf(o, "%5.1f%%  #%d %s\n", r[i].first * 100.0 / th.line.size(), r[i].second, text[r[i].second].c_str());
    }
    for (auto& th : ts) {
        fprintf(o, "-- %lu %s\n", th.id, th.name.c_str()); int was = -1; float since = 0;
        for (auto& s : th.line) { if (s.first > 400) break; const int k = of[s.second]; if (k != was) { if (was >= 0) fprintf(o, "%7.1f %6.1f  #%d\n", since, s.first - since, was); was = k; since = s.first; } }
        CloseHandle(th.h);
    }
    /* the running functions of all threads together: in hundredths of one thread's time */
    std::map<std::string, double> leaf; for (auto& th : ts) for (auto& s : th.line) { const std::string& k = text[of[s.second]]; leaf[th.name.substr(0, 9) + " " + k.substr(0, k.find(' '))] += 100.0 / th.line.size(); }
    std::vector<std::pair<double, std::string>> lr; for (auto& e : leaf) lr.push_back({ e.second, e.first }); std::sort(lr.rbegin(), lr.rend());
    fprintf(o, "== 0 leaves\n"); for (size_t i = 0; i < lr.size() && i < 700; i++) fprintf(o, "%7.2f%%  #0 %s\n", lr[i].first, lr[i].second.c_str());
    fclose(o); fprintf(stderr, "[prof] written\n");
}
static DWORD WINAPI stacks_thread(LPVOID)
{
    for (const char* path = getenv("LAIR_STACKS_REQ");; Sleep(60)) {
        FILE* f = fopen(path, "rb"); if (!f) continue;
        double s = 0; const int n = fscanf(f, "p %lf", &s); fclose(f); remove(path); if (n == 1 && s > 0) profile(s); else dump_stacks();
    }
}
extern "C" unsigned ppu_boot_frames_presented(void);
static DWORD WINAPI dump_thread(LPVOID)
{
    const char* e = getenv("LAIR_DUMP"); const char* p = strchr(e, ':');
    if (!p) return 0;
    if (strncmp(e, "stall", 5)) { Sleep((DWORD)(atof(e) * 1000)); dump(p + 1); return 0; }
    for (unsigned last = 0, still = 0; still < 80; Sleep(100)) {
        const unsigned n = ppu_boot_frames_presented();
        if (n != last || n < 60) still = 0; else still++;
        last = n;
    }
    fprintf(stderr, "[lair] no frame for 8 s\n");
    dump_stacks(); Sleep(300); dump_stacks(); dump(p + 1); fflush(NULL); TerminateProcess(GetCurrentProcess(), 0); return 0;
}
static DWORD WINAPI exit_thread(LPVOID) { Sleep((DWORD)(atof(getenv("LAIR_EXIT")) * 1000)); fflush(NULL); TerminateProcess(GetCurrentProcess(), 0); return 0; }
/* --- who touches this memory? --- the pages are made inaccessible; each fault is noted, the access is let through with
 * a single step and the page is closed again. */
static uint64_t s_wlo, s_whi, s_plo, s_phi; static thread_local uint64_t t_page;
static CRITICAL_SECTION s_wcs; static std::map<std::string, unsigned> s_hits;
static LONG CALLBACK watch_veh(EXCEPTION_POINTERS* ep)
{
    const EXCEPTION_RECORD* r = ep->ExceptionRecord; DWORD o;
    if (r->ExceptionCode == EXCEPTION_SINGLE_STEP && t_page) {
        const uint64_t p = t_page; t_page = 0;
        if (s_phi) VirtualProtect((void*)p, 0x1000, PAGE_NOACCESS, &o);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !s_phi) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t a = r->ExceptionInformation[1];
    if (a < s_plo || a >= s_phi) return EXCEPTION_CONTINUE_SEARCH;
    if (a >= s_wlo && a < s_whi) {
        EnterCriticalSection(&s_wcs);
        std::string k = std::string(r->ExceptionInformation[0] ? "WRITE " : "READ ") + sym_of((DWORD64)r->ExceptionAddress);
        if (!s_hits[k]++ && s_hits.size() < 200) {
            PWSTR tn = NULL; GetThreadDescription(GetCurrentThread(), &tn);
            fprintf(stderr, "[watch] %s guest %08llX thread %ls <-", k.c_str(), (unsigned long long)(a - (uint64_t)(uintptr_t)vm_base), tn ? tn : L"?");
            if (tn) LocalFree(tn);
            CONTEXT c = *ep->ContextRecord; STACKFRAME64 s = {};
            s.AddrPC.Offset = c.Rip; s.AddrFrame.Offset = c.Rbp; s.AddrStack.Offset = c.Rsp; s.AddrPC.Mode = s.AddrFrame.Mode = s.AddrStack.Mode = AddrModeFlat;
            for (int i = 0; i < 9 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &s, &c, NULL, SymFunctionTableAccess64, SymGetModuleBase64, NULL) && s.AddrPC.Offset; i++)
                if (i) fprintf(stderr, " %s", sym_of(s.AddrPC.Offset).c_str());
            fputc('\n', stderr);
        }
        LeaveCriticalSection(&s_wcs);
    }
    t_page = a & ~0xFFFull; VirtualProtect((void*)t_page, 0x1000, PAGE_READWRITE, &o);
    ep->ContextRecord->EFlags |= 0x100;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static DWORD WINAPI watch_thread(LPVOID)
{
    const char* path = getenv("LAIR_WATCH_REQ"); InitializeCriticalSection(&s_wcs);
    lair_symbols();
    for (;; Sleep(60)) {
        FILE* f = fopen(path, "rb"); if (!f) continue;
        unsigned lo = 0, hi = 0; const int n = fscanf(f, "%x %x", &lo, &hi); fclose(f); remove(path); DWORD o;
        if (s_phi) { const uint64_t p = s_plo, e = s_phi; s_phi = 0; Sleep(20); VirtualProtect((void*)p, e - p, PAGE_READWRITE, &o);
            for (auto& h : s_hits) fprintf(stderr, "[watch] total %u %s\n", h.second, h.first.c_str());
            s_hits.clear(); fprintf(stderr, "[watch] off\n"); }
        if (n != 2 || hi <= lo) continue;
        static int reg = 0; if (!reg) { reg = 1; AddVectoredExceptionHandler(1, watch_veh); }
        s_wlo = (uint64_t)(uintptr_t)vm_base + lo; s_whi = (uint64_t)(uintptr_t)vm_base + hi; s_plo = s_wlo & ~0xFFFull;
        const uint64_t e = (s_whi + 0xFFF) & ~0xFFFull;
        VirtualAlloc((void*)s_plo, e - s_plo, MEM_COMMIT, PAGE_READWRITE); fprintf(stderr, "[watch] on %08X-%08X\n", lo, hi);
        s_phi = e; VirtualProtect((void*)s_plo, e - s_plo, PAGE_NOACCESS, &o);
    }
}
void lair_debug_start(void)
{
    if (getenv("LAIR_STACKS_REQ")) CreateThread(NULL, 0, stacks_thread, NULL, 0, NULL);
    if (getenv("LAIR_WATCH_REQ")) CreateThread(NULL, 0, watch_thread, NULL, 0, NULL);
    printf("[lair] pid=%lu vm_base=%llX\n", GetCurrentProcessId(), (unsigned long long)(uintptr_t)vm_base);   /* for scripts/play.py */
    if (getenv("LAIR_DUMP")) CreateThread(NULL, 0, dump_thread, NULL, 0, NULL);
    if (getenv("LAIR_EXIT")) CreateThread(NULL, 0, exit_thread, NULL, 0, NULL);
}
#else
void lair_debug_start(void) {}
#endif
