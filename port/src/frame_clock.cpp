/* The display side of the console, on one thread: it opens the window, raises the vblank the game paces itself with, and
 * runs the RSX command reader (get -> put), which draws and presents.
 *
 * The reader sleeps on the runtime's kick event, so new commands start at once, and on a high-resolution timer for the
 * next vblank. A plain Sleep/GetTickCount clock rounds 16.67 ms to 16 and wakes up to a millisecond late, which shows as
 * uneven frames. */
#include "lair.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static volatile LONG s_presented = 0;
extern "C" unsigned ppu_boot_frames_presented(void) { return (unsigned)s_presented; }

static void present(void) { rsx_d3d12_backend_present(); InterlockedIncrement(&s_presented); }

#define VBLANK_HZ 1000.0         /* how often the game looks whether a frame is due (frame_rate.cpp decides) */

static DWORD WINAPI clock_thread(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"RSX reader");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    int ok = rsx_d3d12_backend_init(1280, 720, getenv("PS3_TITLE")) == 0;
    fprintf(stderr, "[lair] window and D3D12 %s\n", ok ? "ready" : "FAILED");

    LARGE_INTEGER f, q; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&q);
    double next = (double)q.QuadPart;
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    HANDLE waits[2] = { (HANDLE)cellGcm_fifo_kick_event(), timer };
    unsigned last_flip = 0;

    for (;;) {
        QueryPerformanceCounter(&q);
        double wait_us = (next - (double)q.QuadPart) * 1e6 / (double)f.QuadPart;
        if (wait_us > 1000) wait_us = 1000;                   /* at most 1 ms: a label written by the CPU has no event */
        if (wait_us > 0) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(wait_us * 10); if (!due.QuadPart) due.QuadPart = -1;
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            WaitForMultipleObjects(2, waits, FALSE, 10);
        }
        QueryPerformanceCounter(&q);
        const double period = (double)f.QuadPart / VBLANK_HZ;
        int fired = 0;
        for (; (double)q.QuadPart >= next && fired < 240; fired++, next += period) {
            cellGcmTickVBlank();
            cellGcmTickFlip();
        }
        if (fired >= 240) next = (double)q.QuadPart;          /* the PC was asleep or in a debugger: start again from now */
        if (!ok) continue;
        if (cellGcm_take_flip_pending()) { present(); last_flip = cellGcm_flip_request_count(); }
        cellGcm_rsx_process_fifo();
        if (rsx_d3d12_backend_pump_messages() != 0) { ok = 0; ps3_host_quit("window closed"); continue; }
        const unsigned fc = cellGcm_flip_request_count();
        if (fc != last_flip) { present(); last_flip = fc; }
        else if (!fc) rsx_d3d12_backend_present();            /* before the first frame: keep the window alive */
    }
}

void lair_clock_start(void) { CreateThread(NULL, 4u << 20, clock_thread, NULL, 0, NULL); }
