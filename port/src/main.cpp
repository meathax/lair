/* Lair for PC: entry point.
 *
 *     Lair.exe                 play the installed game (data\ next to the exe)
 *     Lair.exe --data=FOLDER   everything the game writes, its settings too, goes there (or RECOMPLAUNCHER_DATA)
 *     Lair.exe --prepare ...   the import without a window: prepare.cpp
 *     Lair.exe EBOOT.elf       developer start: paths from PS3_VFS_ROOT / PS3_GAMEDATA_ROOT / PS3_HDD1_ROOT
 *
 * Sets the runtime up for this title, maps the guest's memory, loads the decrypted executable and runs its main thread
 * here. The window and the RSX command reader are in frame_clock.cpp. */
#include "lair.h"
#include "launcher.h"
#include "import.h"
#include "settings.h"
#include "host_input.h"
#include "ui.h"
#include "ps3emu/vm_watch.h"
#include <windows.h>
#include <timeapi.h>
#include <filesystem>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <functional>
#include <set>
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
 * one of them on a slow core holds up all the rest. It is the threads' default, not a limit: a thread that builds shaders
 * may choose every core (SetThreadSelectedCpuSets). With fewer than six fast cores the game needs the slow ones as well.
 * LAIR_PCORES=0 leaves Windows to choose, 1 keeps to the fast cores however few they are. */
static void use_fast_cores(void)
{
    const char* e = getenv("LAIR_PCORES"); const bool force = e && *e == '1'; if (e && *e == '0') return;
    ULONG len = 0; GetSystemCpuSetInformation(NULL, 0, &len, GetCurrentProcess(), 0);
    std::vector<unsigned char> buf(len);
    if (!len || !GetSystemCpuSetInformation((PSYSTEM_CPU_SET_INFORMATION)buf.data(), len, &len, GetCurrentProcess(), 0)) return;
    int lo = 255, hi = -1; std::vector<ULONG> fast; std::set<int> cores;          /* (a core with hyper-threading counts twice in `fast`) */
    for (int pass = 0; pass < 2; pass++)
        for (ULONG o = 0; o < len;) {
            const SYSTEM_CPU_SET_INFORMATION* s = (const SYSTEM_CPU_SET_INFORMATION*)(buf.data() + o); o += s->Size;
            if (s->Type != CpuSetInformation || s->CpuSet.Group) continue;
            const int c = s->CpuSet.EfficiencyClass;
            if (!pass) { if (c < lo) lo = c; if (c > hi) hi = c; }
            else if (c == hi) { fast.push_back(s->CpuSet.Id); cores.insert(s->CpuSet.CoreIndex); }
        }
    if (hi <= lo || (!force && (fast.size() < 8 || cores.size() < 6))) return;
    if (SetProcessDefaultCpuSets(GetCurrentProcess(), fast.data(), (ULONG)fast.size())) fprintf(stderr, "[lair] hybrid CPU: using its %d fast threads\n", (int)fast.size());
}

/* What this title needs from the runtime. Anything already set (Lair.ini, environment) wins. */
static void title_defaults(void)
{
    lair_default_env("PS3_TITLE", "Lair");
    /* The game does not act on the request to exit (not within 20 s either); a save being written is waited for apart from this. */
    lair_default_env("PS3_QUIT_GRACE_MS", "500");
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
    /* The host mixer already has MMCSS priority. The guest producer polls
     * every 16.7 ms and can't see a full wrap of its 42.7 ms ring. Protect
     * the poll and its upstream workers during shader and loading jobs. */
    lair_default_env("PPU_QOS_AUDIO", "syn_tick_timer_thread");
    lair_default_env("PPU_QOS_INTERACTIVE", "DMXupdateThread,AUDdmxSinkUpdate");
    /* NextSynth checks its previous SPURS job before filling the ring.
     * The priority-1 job shares the Extra SPU with two priority-8 lists. */
    lair_default_env("SPURS_QOS_AUDIO", "Extra:");
    /* The job manager polls its empty queues with the same line reads for as long as it is idle: that is not a hang. */
    lair_default_env("SPU_DMA_REPEAT_SECS", "1000000");
    /* Jobs are queued first and released by the queue's ready count once their buffers exist; a queue whose count is 0
     * must not run. And a job manager must start over after its SPU was idle, as on the console: one job leaks DMA tags. */
    lair_default_env("SPURS_IDLE_PROBE", "0");
    lair_default_env("SPURS_PM_RELOAD", "1");
    /* VCRmulti posts batches of short jobs and immediately waits for
     * results. Admit idle workers while the ready-count lock is held. */
    lair_default_env("SPURS_DIRECT_READY", "1");
    /* The render thread repeatedly reuses lines previously reserved by SPU
     * jobs. Keep the writer lock, but skip scanning every SPU when none
     * can still hold the line. */
    lair_default_env("PS3RECOMP_SPU_LIVE_HOLDERS", "1");
    /* The same for the PPU side (PS3RECOMP_PPU_RESV_OPEN_COUNT=1) is off. stables freezes with it on or off, so it is not
     * the only cause, but with it on one run also ended in a list that had become a ring, not seen with it off. */
    /* It maps its own memory for the RSX, one page at a time, when asking for a page's offset fails. */
    lair_default_env("GCM_A2O_AUTOMAP", "0");
    /* Its memory copies (streamed textures, the exposure image) are NV0039 on subchannel 1. */
    lair_default_env("GCM_SUBCH1_2D", "1");
    /* It averages the last step of its bloom chain on the CPU to set the exposure: that image must reach its memory. */
    lair_default_env("RSX_SMALL_RT_WRITEBACK", "20x11");
    /* A jump to itself in the command buffer is a hole an SPU job is about to fill: the RSX waits as long as it takes. */
    lair_default_env("GCM_PARK_GRACE_MS", "20000");
    lair_default_env("GCM_TITLE_RING_RECYCLE", "0");
    /* New commands wake the RSX reader at once instead of at its next look, up to 1 ms later. */
    lair_default_env("PS3RECOMP_GCM_PPU_PUT_KICK", "1");
    /* The record of command blocks written by SPUs serves only to find the way back after a broken command buffer. */
    lair_default_env("GCM_SPU_BLOCKS", "0");
    lair_default_env("GCM_WAITFLIP_RESET", "1");   // the 3D state starts every frame from the console's defaults
    /* A frame is little work for the GPU, but behind a program that keeps it busy each piece would wait its turn. */
    lair_default_env("RSX_QUEUE_PRIORITY", "high");
    lair_default_env("RSX_ASYNC_HOLD", "8");             /* a scene whose shaders are new to this PC starts complete, a moment later */
    lair_default_env("RSX_ENCODE_THREAD", "1");          /* the draws are translated on one thread and recorded for D3D12 on another */
    lair_default_env("RSX_PRESENT_SKIP", "1");           /* and the desktop, which waits for it too, must not hold the game up */
    /* host_input.cpp reads the devices; the runtime's own pad stays idle. */
    lair_default_env("PAD_NO_HOST", "1");
}

static fs::path exe_dir(void) { static wchar_t p[32768]; GetModuleFileNameW(NULL, p, 32768); return fs::path(p).parent_path(); }

bool lair_hosted(void) { const char* e = getenv("RECOMPLAUNCHER"); return e && *e == '1'; }

static int fail(const char* msg, int code)
{
    fprintf(stderr, "%s\n", msg);
    if (!lair_hosted()) MessageBoxA(NULL, msg, "Lair", MB_OK | MB_ICONERROR);
    return code;
}

struct Options { fs::path data, game, program; bool own_data = false, named = false, prepare = false; std::string elf, bad; };
/* --name=value or --name value; an empty value is none (an input that was left out). (The narrow arguments are UTF-8: lair.manifest.) */
static Options options(int argc, char** argv)
{
    Options o;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i]; bool taken = false;
        if (a == "--prepare") { o.prepare = true; continue; }
        for (const auto& [name, to] : { std::pair<std::string, fs::path*>{ "--data", &o.data }, { "--game", &o.game }, { "--program", &o.program } }) {
            if (a == name && i + 1 < argc) { *to = argv[++i]; taken = true; }
            else if (a.compare(0, name.size() + 1, name + "=") == 0) { *to = a.substr(name.size() + 1); taken = true; }
        }
        if (taken) continue;
        if (a[0] != '-' && !a.empty() && o.elf.empty() && !lair_hosted()) o.elf = a; else o.bad = a;
    }
    o.named = !o.data.empty();
    const wchar_t* e = _wgetenv(L"RECOMPLAUNCHER_DATA");
    if (o.data.empty() && e && *e) o.data = e;
    o.own_data = !o.data.empty();
    std::error_code ec; o.data = o.own_data ? fs::absolute(o.data, ec).lexically_normal() : exe_dir() / "data";      /* (the working folder changes) */
    return o;
}

/* One game per data folder: a second one would write over the first one's save. A second start brings the window of the
 * running game to the front, or waits for a game that is still closing. True: this one goes on. */
static bool only_one(const fs::path& data, bool wait = true)
{
    std::wstring key = data.wstring(); CharLowerW(key.data());
    const HANDLE m = CreateMutexW(NULL, FALSE, (L"Local\\Lair-" + std::to_wstring(std::hash<std::wstring>()(key))).c_str());      /* kept until the end */
    for (int i = 0; m && WaitForSingleObject(m, 100) == WAIT_TIMEOUT; i++) {
        if (!wait) return false;
        HWND w = NULL;
        EnumWindows([](HWND h, LPARAM out) -> BOOL {
            wchar_t c[64] = L"", mine[1024] = L"", its[1024] = L""; DWORD id = 0, n = 1024; GetClassNameW(h, c, 64);
            if (!IsWindowVisible(h) || (wcscmp(c, L"ps3recomp_d3d12_engine") && wcscmp(c, L"LairLauncher"))) return TRUE;
            GetWindowThreadProcessId(h, &id); GetModuleFileNameW(NULL, mine, 1024);
            const HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id); const bool same = p && QueryFullProcessImageNameW(p, 0, its, &n) && !_wcsicmp(mine, its); if (p) CloseHandle(p);
            if (same) *(HWND*)out = h;
            return !same;
        }, (LPARAM)&w);
        if (w) {
            if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
            SetForegroundWindow(w);
            /* A game that was quit from its menu keeps its window for the moment ps3_host_quit gives it. The launcher closes at once. */
            wchar_t c[64] = L""; GetClassNameW(w, c, 64);
            return wcscmp(c, L"LairLauncher") && WaitForSingleObject(m, 5000) != WAIT_TIMEOUT;
        }
        if (i == 150) { fail("Lair is already running.", EXIT_LAIR_RUNNING); return false; }
    }
    return true;
}

/* A program without a console has nowhere to print to: what it says goes to logs\lair.log in the data folder, beside
 * those of the last four starts. */
static void log_to(const fs::path& dir)
{
    if (!lair_hosted() && _get_osfhandle(_fileno(stderr)) >= 0) return;       /* there is a console, or the output is redirected */
    const auto name = [&](int i) { return dir / (i ? "lair." + std::to_string(i) + ".log" : std::string("lair.log")); };
    std::error_code ec; fs::create_directories(dir, ec);
    for (int i = 4; i > 0; i--) fs::rename(name(i - 1), name(i), ec);
    if (!_wfreopen(name(0).c_str(), L"w", stderr)) return;
    FILE* const out = _wfreopen(L"NUL", L"w", stdout); if (out) _dup2(_fileno(stderr), _fileno(out));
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

    const Options opt = options(argc, argv); std::string elf = opt.elf;
    if (!opt.bad.empty()) return fail(("Unknown option: " + opt.bad).c_str(), EXIT_LAIR_USAGE);
    /* The program for players has no console of its own: typed at a prompt, the setup writes to that one. */
    if (opt.prepare && !lair_hosted() && _get_osfhandle(_fileno(stdout)) < 0 && AttachConsole(ATTACH_PARENT_PROCESS)) { if (_wfreopen(L"CONOUT$", L"w", stdout)) setvbuf(stdout, NULL, _IONBF, 0); }
    if (opt.prepare && !only_one(opt.data, false)) { puts("Lair is already running, or its setup is. Close it and try again."); return EXIT_LAIR_RUNNING; }
    if (opt.prepare) return lair_prepare(opt.data, opt.game, opt.program);
    if (elf.empty()) {
        /* Windows N comes without it, and the films are decoded with it. */
        if (!LoadLibraryW(L"mfplat.dll") || !LoadLibraryW(L"mfreadwrite.dll"))
            return fail("Windows is missing its Media Feature Pack, which the game's films need. Add it in Settings, System, Optional features, and start Lair again.", EXIT_LAIR_NO_MEDIA);
        const fs::path& d = opt.data; { std::error_code ec; fs::create_directories(d, ec); }
        if (!only_one(d)) return lair_hosted() ? EXIT_LAIR_RUNNING : 0;
        /* A launcher that names the folder has its own setup (--prepare); without it the window below is the setup. */
        if (lair_hosted() && opt.named && !import_ready(d)) return fail("The game's files are missing or damaged.", EXIT_LAIR_NO_GAME);
        if (!lair_launcher(d)) return 0;               /* the first start: the game comes from the player's disc */
        std::error_code ec; fs::create_directories(d / "save", ec); fs::create_directories(d / "cache", ec);
        log_to(d / "logs");
        if (opt.own_data) lair_default_env("LAIR_INI", (d / "Lair.ini").string().c_str());      /* an update replaces what is beside the program */
        elf = (d / "EBOOT.elf").string();
        lair_default_env("PS3_VFS_ROOT", (d / "disc").string().c_str());
        lair_default_env("PS3_GAMEDATA_ROOT", (d / "save").string().c_str());
        lair_default_env("PS3_HDD1_ROOT", (d / "cache").string().c_str());
        lair_default_env("PS3RECOMP_DXBC_CACHE", (opt.own_data ? d / "cache" / "shaders" : d / "shaders").string().c_str());      /* what the renderer has compiled, for the next start */
        lair_default_env("PS3RECOMP_GUEST_LIST", "0");      /* a developer's list, read at every start and used by nothing here */
        SetCurrentDirectoryW(d.c_str());
    }
    title_defaults();
    lair_settings_load();
    lair_settings_startup();
    use_fast_cores();

    AddVectoredExceptionHandler(1, vm_commit_fault);
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;                       /* every guest address is backed: no bounds check needed */
    if (!vm_base) return fail("Could not reserve memory for the game. Close other programs and try again.", EXIT_LAIR_NO_MEMORY);
    const uint32_t entry = ppu_load_elf(elf.c_str());
    if (!entry) return fail("The game program could not be loaded. To reimport it, move data\\EBOOT.elf aside and restart Lair. Keep data\\save for your saved games.", EXIT_LAIR_NO_GAME);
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
    lair_picture_init();
    lair_clock_start();
    g_ppu_main_stack_addr = STACK_TOP - STACK_SIZE;
    g_ppu_main_stack_size = STACK_SIZE;
    ppu_run(entry, STACK_TOP);
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
}
