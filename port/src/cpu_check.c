/* Lair's code is built for processors with AVX2, FMA and BMI. Without them it would end in a crash without a word, so this
 * runs before any other code of the program (the C runtime calls .CRT$XI entries first) and says it. This one file is built
 * for every x64 processor (CMakeLists.txt). */
#include <windows.h>
#include <intrin.h>
#include <stdlib.h>

static int enough(void)
{
    int r[4]; __cpuid(r, 0); if (r[0] < 7) return 0;
    __cpuid(r, 1); const int c = r[2];
    if (!(c & 1 << 12) || !(c & 1 << 22) || !(c & 1 << 27) || !(c & 1 << 28) || !(c & 1 << 29)) return 0;      /* FMA, MOVBE, OSXSAVE, AVX, F16C */
    unsigned lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); if ((lo & 6) != 6) return 0;      /* Windows keeps the wide registers */
    __cpuidex(r, 7, 0); if (!(r[1] & 1 << 5) || !(r[1] & 1 << 3) || !(r[1] & 1 << 8)) return 0;                    /* AVX2, BMI1, BMI2 */
    __cpuid(r, (int)0x80000000); if ((unsigned)r[0] < 0x80000001u) return 0;
    __cpuid(r, (int)0x80000001); return r[2] >> 5 & 1;                                                            /* LZCNT */
}
static int __cdecl check(void)
{
    char t[4];
    int ok = enough();
#ifdef LAIR_DEV
    if (GetEnvironmentVariableA("LAIR_TEST_OLD_CPU", t, sizeof t)) ok = 0;
#endif
    if (ok) return 0;
    static const char msg[] = "Lair needs a processor with AVX2 (Intel Core of 2013, AMD Ryzen, or newer).";
    DWORD n; const HANDLE e = GetStdHandle(STD_ERROR_HANDLE); if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, msg, sizeof msg - 1, &n, NULL);
    if (!GetEnvironmentVariableA("RECOMPLAUNCHER", t, sizeof t) && !GetEnvironmentVariableA("RSX_WINDOW_HIDDEN", t, sizeof t)) MessageBoxA(NULL, msg, "Lair", MB_OK | MB_ICONERROR);
    ExitProcess(1);
}
#pragma section(".CRT$XIB", long, read)
__declspec(allocate(".CRT$XIB")) __attribute__((used)) int (__cdecl* const lair_cpu_check)(void) = check;
