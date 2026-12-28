/* The display side of the console, on one thread: it opens the window, raises the vblank the game paces itself with, and
 * runs the RSX command reader (get -> put), which draws and presents.
 *
 * The reader sleeps on the runtime's kick event, so new commands start at once, and on a high-resolution timer for the
 * next vblank. A plain Sleep/GetTickCount clock rounds 16.67 ms to 16 and wakes up to a millisecond late, which shows as
 * uneven frames. */
#include "lair.h"
#include "launcher.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

extern "C" { int rsx_d3d12_engine_active(void); void rsx_d3d12_set_modal_tick(void (*)(int may_wait)); }

static volatile LONG s_presented = 0;
extern "C" unsigned ppu_boot_frames_presented(void) { return (unsigned)s_presented; }

static void present(void) { rsx_d3d12_backend_present(); InterlockedIncrement(&s_presented); }

#define VBLANK_HZ 1000.0         /* how often the game looks whether a frame is due (frame_rate.cpp decides) */

static HANDLE s_waits[2];        /* new commands, the timer */
static bool s_open;              /* the window is there */

/* LAIR_FRAME_TRACE_MS: account for the time between engine presents on the reader.
 * A flip in the FIFO presents inside the drain. The messages phase also includes time
 * between turns, including Windows' modal loop. Only the reader touches the totals. */
enum Phase { Messages, Idle, Ticks, Fifo, Present, PhaseCount };
#ifdef LAIR_DEV
extern "C" { extern uint32_t g_rsx_engine_frame; uint32_t cellGcm_user_queue_depth(void); }
static double s_trace_ms;
static void phase(Phase p, LONGLONG stamp = 0)
{
    if (!s_trace_ms) return;
    static struct { LONGLONG at, start, sum[PhaseCount], peak[PhaseCount]; unsigned frame, turns; } r;
    LARGE_INTEGER q;
    if (!stamp) { QueryPerformanceCounter(&q); stamp = q.QuadPart; }
    if (!r.at) { r.at = r.start = stamp; r.frame = g_rsx_engine_frame; }
    const LONGLONG elapsed = stamp - r.at;
    r.at = stamp; r.sum[p] += elapsed;
    if (elapsed > r.peak[p]) r.peak[p] = elapsed;
    if (p == Messages) r.turns++;
    if (r.frame == g_rsx_engine_frame) return;
    LARGE_INTEGER freq; QueryPerformanceFrequency(&freq);
    const double ms = 1000.0 / (double)freq.QuadPart, total = (stamp - r.start) * ms;
    if (total >= s_trace_ms) {
        fprintf(stderr, "[frame-clock] frame %u %.2f ms at %.6f QPC, %u turns, total/max ms "
                "idle %.2f/%.2f ticks %.2f/%.2f fifo %.2f/%.2f present %.2f/%.2f messages %.2f/%.2f, user queue %u\n",
                r.frame, total, stamp / (double)freq.QuadPart, r.turns,
                r.sum[Idle]*ms, r.peak[Idle]*ms, r.sum[Ticks]*ms, r.peak[Ticks]*ms,
                r.sum[Fifo]*ms, r.peak[Fifo]*ms, r.sum[Present]*ms, r.peak[Present]*ms,
                r.sum[Messages]*ms, r.peak[Messages]*ms, cellGcm_user_queue_depth());
        QueryPerformanceCounter(&q); stamp = q.QuadPart;  /* exclude the diagnostic write */
    }
    r = {}; r.at = r.start = stamp; r.frame = g_rsx_engine_frame;
}
#else
static inline void phase(Phase, LONGLONG = 0) {}
#endif

/* One turn: wait for new commands or the next vblank, raise the vblanks that are due, draw and present. */
static void turn(bool wait)
{
    static LARGE_INTEGER f; static double next; static unsigned last_flip;
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    phase(Messages, q.QuadPart);
    if (!f.QuadPart) { QueryPerformanceFrequency(&f); next = (double)q.QuadPart; }
    double wait_us = wait ? (next - (double)q.QuadPart) * 1e6 / (double)f.QuadPart : 0;
    if (wait_us > 1000) wait_us = 1000;                       /* at most 1 ms: a label the CPU writes outside the vblank, flip and user handlers has no event */
    if (wait_us > 0) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(wait_us * 10); if (!due.QuadPart) due.QuadPart = -1;
        SetWaitableTimer(s_waits[1], &due, 0, NULL, NULL, FALSE);
        WaitForMultipleObjects(2, s_waits, FALSE, 10);
    }
    QueryPerformanceCounter(&q);
    phase(Idle, q.QuadPart);
    const double period = (double)f.QuadPart / VBLANK_HZ;
    int fired = 0;
    for (; (double)q.QuadPart >= next && fired < 240; fired++, next += period) {
        cellGcmTickVBlank();
        cellGcmTickFlip();
    }
    if (fired >= 240) next = (double)q.QuadPart;              /* the PC was asleep or in a debugger: start again from now */
    if (!s_open) return;
    phase(Ticks);
    if (cellGcm_take_flip_pending()) { present(); last_flip = cellGcm_flip_request_count(); phase(Present); }
    cellGcm_rsx_process_fifo();
    phase(Fifo);
    const unsigned fc = cellGcm_flip_request_count();
    if (fc != last_flip) { present(); last_flip = fc; phase(Present); }
    else if (!fc) { rsx_d3d12_backend_present(); phase(Present); }    /* before the first frame: keep the window alive */
}

/* While the window is moved or sized with the mouse, Windows keeps this thread in a loop of its own, which calls this:
 * the game goes on until the next message. */
static void window_held(int may_wait)
{
    do turn(may_wait != 0); while (may_wait && !HIWORD(GetQueueStatus(QS_ALLINPUT)));
}

/* Without the renderer there is no picture and nothing that could close the game. */
static void no_renderer(void)
{
    MSG quit; while (PeekMessageW(&quit, NULL, WM_QUIT, WM_QUIT, PM_REMOVE)) {}       /* from the window of the failed start: it would close the message box */
    const char* const hidden = getenv("RSX_WINDOW_HIDDEN");
    if (!lair_hosted() && (!hidden || !*hidden || *hidden == '0'))
        MessageBoxA(NULL, "Lair needs a graphics card and driver with Direct3D 12.\nUpdate the graphics driver and try again.", "Lair",
                    MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(), EXIT_LAIR_NO_D3D12);                 /* not exit(): the game's threads are running */
}

static DWORD WINAPI clock_thread(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"RSX reader");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#ifdef LAIR_DEV
    if (const char* e = getenv("LAIR_FRAME_TRACE_MS")) { const double ms = atof(e); if (ms > 0) s_trace_ms = ms; }
#endif
    /* Only the draw engine can draw this game; a developer may ask for another renderer. */
    const bool other = getenv("RSX_BACKEND") || getenv("PS3RECOMP_RSX_ENGINE");
    s_open = rsx_d3d12_backend_init(1280, 720, getenv("PS3_TITLE")) == 0 && (other || rsx_d3d12_engine_active());
    fprintf(stderr, "[lair] window and D3D12 %s\n", s_open ? "ready" : "FAILED");
    if (!s_open) no_renderer();

    s_waits[0] = (HANDLE)cellGcm_fifo_kick_event();
    s_waits[1] = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!s_waits[1]) s_waits[1] = CreateWaitableTimerW(NULL, FALSE, NULL);
    rsx_d3d12_set_modal_tick(window_held);

    for (;;) {
        turn(true);
        if (s_open && rsx_d3d12_backend_pump_messages() != 0) { s_open = false; ps3_host_quit("window closed"); }
    }
}

void lair_clock_start(void) { CreateThread(NULL, 4u << 20, clock_thread, NULL, 0, NULL); }
