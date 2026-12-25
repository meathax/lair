/* Lair for PC: entry point.
 *
 *     Lair.exe                 play the installed game (data\ next to the exe)
 *     Lair.exe EBOOT.elf       developer start: paths from PS3_VFS_ROOT / PS3_GAMEDATA_ROOT / PS3_HDD1_ROOT
 *
 * Sets the runtime up for this title, maps the guest's memory, loads the decrypted executable and runs its main thread
 * here. The window and the RSX command reader are in frame_clock.cpp. */
#include "lair.h"
#include "launcher.h"
#include "settings.h"
#include "host_input.h"
#include "ui.h"
#include "ps3emu/vm_watch.h"
#include <windows.h>
#include <timeapi.h>
#include <filesystem>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>
#pragma comment(lib, "winmm.lib")

namespace fs = std::filesystem;
uint8_t* vm_base = nullptr;

#define VM_SIZE     0x100010000ull      /* the whole 32-bit guest space and a 64 KB guard */
#define STACK_TOP   0x0FF00000u         /* main thread, below the 0x10000000 segment */
#define STACK_SIZE  0x00100000u

void lair_default_env(const char* name, const char* value)
{
    const char* cur = getenv(name);
    if (!cur || !*cur) _putenv_s(name, value);
}

/* 64 KB pages are committed when the guest first touches them. A write to a page the renderer watches (one that holds a
 * texture it has a copy of) opens that page and tells the renderer. */
static LONG WINAPI vm_commit_fault(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        const ULONG_PTR a = ep->ExceptionRecord->ExceptionInformation[1]; const uintptr_t b = (uintptr_t)vm_base;
        if (b && a >= b && a < b + VM_SIZE) {
            if (vm_watch_fault(a, ep->ExceptionRecord->ExceptionInformation[0] == 1)) return EXCEPTION_CONTINUE_EXECUTION;
            MEMORY_BASIC_INFORMATION mi; DWORD was;
            if (!VirtualQuery((void*)a, &mi, sizeof mi)) return EXCEPTION_CONTINUE_SEARCH;
            if (mi.State == MEM_RESERVE) return vm_commit_reserved((void*)(a & ~(uintptr_t)0xFFFF), 0x10000) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
            /* another thread has just opened or committed it, or it was left closed */
            if ((mi.Protect & PAGE_READWRITE) || VirtualProtect((void*)(a & ~(uintptr_t)0xFFF), 0x1000, PAGE_READWRITE, &was)) return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* Intel hybrid CPUs: keep the game on the fast cores. The console's threads hand work to each other in microseconds;
 * one of them on a slow core holds up all the rest. LAIR_PCORES=0 leaves Windows to choose. */
static void use_fast_cores(void)
{
    const char* e = getenv("LAIR_PCORES"); if (e && *e == '0') return;
    ULONG len = 0; GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
    std::vector<unsigned char> buf(len);
    if (!len || !GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf.data(), len, &len, GetCurrentProcess(), 0)) return;
    int lo = 255, hi = -1, n = 0; DWORD_PTR mask = 0, pm = 0, sm = 0;
    for (int pass = 0; pass < 2; pass++)
        for (ULONG o = 0; o < len;) {
            const SYSTEM_CPU_SET_INFORMATION* s = (const SYSTEM_CPU_SET_INFORMATION*)(buf.data() + o); o += s->Size;
            if (s->Type != CpuSetInformation || s->CpuSet.Group) continue;
            const int c = s->CpuSet.EfficiencyClass;
            if (!pass) { if (c < lo) lo = c; if (c > hi) hi = c; }
            else if (c == hi) { mask |= (DWORD_PTR)1 << s->CpuSet.LogicalProcessorIndex; n++; }
        }
    if (hi <= lo || n < 8 || !GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) || !(mask & pm)) return;
    if (SetProcessAffinityMask(GetCurrentProcess(), mask & pm)) fprintf(stderr, "[lair] hybrid CPU: using its %d fast threads\n", n);
}

/* What this title needs from the runtime. Anything already set (Lair.ini, environment) wins. */
static void title_defaults(void)
{
    lair_default_env("PS3_TITLE", "Lair");
    /* Its vblank, flip and user handlers run on libgcm's own interrupt thread; the default runs them on whichever game
     * thread makes the next firmware call, which may hold the very lock the handler wants. */
    lair_default_env("GCM_INTR_THREAD", "1");
    /* Each frame's commands begin with a wait for label 0x48, which the vblank handler writes when the previous frame is
     * shown. Without the wait the RSX runs ahead, the game's frame queue overflows and every fourth frame waits a second. */
    lair_default_env("GCM_SEMA_ACQUIRE", "1");
    lair_default_env("GCM_WAITFLIP_PPU", "0");
    /* The water's waves and normals are computed into square textures of up to 512, level by level: at the game's size
     * whatever the picture's, or the small levels no longer fit the large ones. */
    lair_default_env("RSX_SCALE_SQUARE", "512");
    /* This player calls EndSeq itself. Loading can pause a film for seconds.
     * An idle drain then flushes the decoder's reference frames mid-sequence,
     * leaving the player waiting for a picture that can no longer be decoded. */
    lair_default_env("VDEC_IDLE_DRAIN_MS", "0");
    /* The job manager polls its empty queues with the same line reads for as long as it is idle: that is not a hang. */
    lair_default_env("SPU_DMA_REPEAT_SECS", "1000000");
    /* Jobs are queued first and released by the queue's ready count once their buffers exist; a queue whose count is 0
     * must not run. And a job manager must start over after its SPU was idle, as on the console: one job leaks DMA tags. */
    lair_default_env("SPURS_IDLE_PROBE", "0");
    lair_default_env("SPURS_PM_RELOAD", "1");
    /* It maps its own memory for the RSX, one page at a time, when asking for a page's offset fails. */
    lair_default_env("GCM_A2O_AUTOMAP", "0");
    /* Its memory copies (streamed textures, the exposure image) are NV0039 on subchannel 1. */
    lair_default_env("GCM_SUBCH1_2D", "1");
    /* It averages the last step of its bloom chain on the CPU to set the exposure: that image must reach its memory. */
    lair_default_env("RSX_SMALL_RT_WRITEBACK", "20x11");
    /* A jump to itself in the command buffer is a hole an SPU job is about to fill: the RSX waits as long as it takes. */
    lair_default_env("GCM_PARK_GRACE_MS", "20000");
    lair_default_env("GCM_TITLE_RING_RECYCLE", "0");
    lair_default_env("GCM_WAITFLIP_RESET", "1");   // the 3D state starts every frame from the console's defaults
    /* A frame is little work for the GPU, but behind a program that keeps it busy each piece would wait its turn. */
    lair_default_env("RSX_QUEUE_PRIORITY", "high");
    lair_default_env("RSX_ASYNC_HOLD", "8");             /* a scene whose shaders are new to this PC starts complete, a moment later */
    lair_default_env("RSX_ENCODE_THREAD", "1");          /* the draws are translated on one thread and recorded for D3D12 on another */
    lair_default_env("RSX_PRESENT_SKIP", "1");           /* and the desktop, which waits for it too, must not hold the game up */
    /* host_input.cpp reads the devices; the runtime's own pad stays idle. */
    lair_default_env("PAD_NO_HOST", "1");
}

static fs::path exe_dir(void) { wchar_t p[MAX_PATH]; GetModuleFileNameW(NULL, p, MAX_PATH); return fs::path(p).parent_path(); }

static int fail(const char* msg)
{
    fprintf(stderr, "%s\n", msg);
    MessageBoxA(NULL, msg, "Lair", MB_OK | MB_ICONERROR);
    return 1;
}

static void guest_caller(uint32_t opd, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h)
{ ppu_guest_call(opd, a, b, c, d, e, f, g, h); }

int main(int argc, char** argv)
{
    lair_crash_install();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);     /* before the screen's size is asked for: true pixels */
    timeBeginPeriod(1);
    setvbuf(stdout, NULL, _IONBF, 0);
    SetThreadDescription(GetCurrentThread(), L"game main");

    std::string elf = argc > 1 ? argv[1] : "";
    if (elf.empty()) {
        const fs::path d = exe_dir() / "data";
        if (!lair_launcher(d)) return 0;               /* the first start: the game comes from the player's disc */
        std::error_code ec; fs::create_directories(d / "save", ec); fs::create_directories(d / "cache", ec);
        elf = (d / "EBOOT.elf").string();
        lair_default_env("PS3_VFS_ROOT", (d / "disc").string().c_str());
        lair_default_env("PS3_GAMEDATA_ROOT", (d / "save").string().c_str());
        lair_default_env("PS3_HDD1_ROOT", (d / "cache").string().c_str());
        lair_default_env("PS3RECOMP_DXBC_CACHE", (d / "shaders").string().c_str());      /* what the renderer has compiled, for the next start */
        SetCurrentDirectoryW(d.c_str());
    }
    title_defaults();
    lair_settings_load();
    lair_settings_startup();
    use_fast_cores();

    AddVectoredExceptionHandler(1, vm_commit_fault);
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;                       /* every guest address is backed: no bounds check needed */
    if (!vm_base) return fail("Could not reserve memory for the game. Close other programs and try again.");
    const uint32_t entry = ppu_load_elf(elf.c_str());
    if (!entry) return fail("The game program could not be loaded. To reimport it, move data\\EBOOT.elf aside and restart Lair. Keep data\\save for your saved games.");
    vm_watch_init(vm_base, VM_SIZE);       /* from here on: the program's own loading is done */
    ppu_vfs_root = getenv("PS3_VFS_ROOT") ? getenv("PS3_VFS_ROOT") : ".";
    cellGame_init_from_paramsfo((std::string(ppu_vfs_root) + "/PS3_GAME/PARAM.SFO").c_str());

    ppu_recomp_register();
    ps3_load_prx_modules();
    ppu_hle_init();
    ppu_sysprx_register();
    ppu_fs_register();
    lv2_init_syscalls();
    lair_args_install(); lair_joblist_install();
    lair_debug_start();
    { extern void ps3_sampler_start(void); ps3_sampler_start(); }      /* PS3_SAMPLE=<ms> */

    g_ps3_guest_caller = guest_caller;
    lair_host_input_start();
    lair_ui_start();
    lair_clock_start();
    g_ppu_main_stack_addr = STACK_TOP - STACK_SIZE;
    g_ppu_main_stack_size = STACK_SIZE;
    ppu_run(entry, STACK_TOP);
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
}
