/* Frame rate: the original's own variable-rate frame queue, on the real clock.
 *
 * The game counts time in vblanks. For each frame its renderer estimates how many the work took, averages the last 15,
 * uses that as the time step of the whole game and shows the frame for just as long. On the console a vblank is 1/60 s,
 * so nothing is ever faster than 60 or finer than steps of 16.7 ms.
 *
 * Here a vblank is a millisecond, which only sets how often the queue is looked at. When a frame may be shown is decided
 * by the clock and the frame limit (counting vblanks would lose time: those that pass while the reader is drawing arrive
 * as one), and the time step is measured.
 *
 * Queue: +24 lock, +30 frames of 0x30 bytes (+0 state, +4 vblanks to wait), +130 vblanks since the last frame was shown,
 * +138 time of the last vblank, +140 f32 length of a vblank in ms, +148 four f32 time steps waiting (+158 how many),
 * +188 fewest and +18C most vblanks a frame may count, +190 the last 15 counts (+208 how many, +20C next, +210 their sum). */
#include "lair.h"
#include "tune.h"
#include "settings.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

void func_00408B08_lifted(ppu_context* ctx);       /* (queue) -> f1: the next time step in seconds */
void func_00408CBC_lifted(ppu_context* ctx);       /* (queue, seconds): show the frame being built that long after the last */
void func_00409D14_lifted(ppu_context* ctx);       /* vblank: (&{?, queue}) shows the next frame if it is ready and due */
void func_00409FA0_lifted(ppu_context* ctx);       /* the GPU has finished a frame: (queue), the same */
void func_004088B0(ppu_context* ctx);              /* (queue) forget the last counts */
void func_0046BE4C(ppu_context* ctx);              /* -> the game's clock */

extern "C" unsigned rsx_d3d12_presents_skipped(void);

static double now(void)
{
    static LARGE_INTEGER f; LARGE_INTEGER q; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q); return (double)q.QuadPart / (double)f.QuadPart;
}

/* The screen's refresh rate, looked up again now and then: the window may be moved to another screen. 0: not known, as in
 * a session nobody is connected to. */
static double refresh_rate(double t)
{
    static double at = -9, hz = 0; if (t - at < 2) return hz; at = t; hz = 0;
    MONITORINFOEXW mi; mi.cbSize = sizeof mi; DEVMODEW dm = {}; dm.dmSize = sizeof dm; HWND w = FindWindowA("ps3recomp_d3d12_engine", NULL);
    if (GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 23)
        hz = dm.dmDisplayFrequency;
    return hz;
}

/* Seconds between two frames, 0 = as soon as they are ready. With V-Sync, a limit at the screen's own rate or above is
 * left to the screen, as two clocks that nearly agree drop or repeat a frame every few seconds; ours then only keeps a
 * little above it, for when the screen does not hold the game back (another program in front, the monitor asleep). */
static double interval(double t)
{
    const int limit = lair_fps_limit(); if (limit <= 0) return 0;
    const double hz = lair_set[S_VSYNC] ? refresh_rate(t) : 0;
    return 1.0 / (hz > 0 && limit > hz - 1.5 ? hz * 1.03 : limit);
}

static double s_due;                                /* when the next frame may be shown */

/* Around the two places that show a frame: the count they compare with the frame's wait (1) says "not yet" or "now". */
static bool before(uint32_t queue)
{
    const bool due = now() >= s_due; g_w32(queue + 0x130, due ? 2 : 0); return due;
}
static void after(uint32_t queue, bool due)
{
    if (!due || g_r32(queue + 0x130) != 1) return;  /* it starts again from 1 when a frame is shown */
    const double t = now(), i = interval(t); s_due += i; if (s_due < t - i * .5 || !i) s_due = t + i * .5;      /* a little late: the next is on time again */
}

void func_00409D14(ppu_context* ctx)
{
    const uint32_t queue = g_r32((uint32_t)ctx->gpr[3] + 4); const bool due = before(queue);
    func_00409D14_lifted(ctx); after(queue, due);
}

void func_00409FA0(ppu_context* ctx)
{
    const uint32_t queue = (uint32_t)ctx->gpr[3]; const bool due = before(queue);
    { GuestCall c(ctx); func_0046BE4C(&c); g_w32(queue + 0x138, (uint32_t)(c.gpr[3] >> 32)); g_w32(queue + 0x13C, (uint32_t)c.gpr[3]); }   /* it does so only just after a vblank */
    func_00409FA0_lifted(ctx); after(queue, due);
}

/* The time step the game uses is its estimate of the work, not a measurement. What it leaves out (a wait for the
 * display, another program) would slow the game down, so the sum of the steps is held to the real clock. */
static double correct(double dt)
{
    static double last, owed, avg; const double t = now(), real = t - last; last = t;
    if (real > .25) { owed = 0; avg = 0; return dt > .1 || dt <= 0 ? 1 / 60. : dt; }       /* loading, a film: no catching up */
    avg = avg > 0 ? avg + (real - avg) * .125 : real;
    owed += real;
    double step = avg + (owed - avg) * .10;                                   /* the average, pulled gently towards the truth */
    if (step < real * .5) step = real * .5; if (step > .1) step = .1; if (step < 0) step = 0;
    owed -= step; if (owed > .1) owed = .1; if (owed < -.1) owed = -.1;
    return step;
}

void func_00408B08(ppu_context* ctx)
{
#ifdef LAIR_DEV
    if (const float slow = TUNE("rslow", 0)) Sleep((DWORD)slow);
#endif
    const uint32_t queue = (uint32_t)ctx->gpr[3]; static uint32_t to;
    if (to != queue) {
        to = queue; g_wf(queue + 0x140, 1.0f); g_w32(queue + 0x188, 1); g_w32(queue + 0x18C, 250);
        GuestCall c(ctx); func_004088B0(&c);
    }
    func_00408B08_lifted(ctx);
    const double guess = ctx->fpr[1], step = correct(guess);
#ifdef LAIR_DEV
    static const bool own = getenv("LAIR_DT") && *getenv("LAIR_DT") == '0';
    static double t0, a, b, hi, lo = 9; static int n; static unsigned skipped; const double t = now(); if (!t0) t0 = t;
    a += guess; b += step; n++; if (step > hi) hi = step; if (step < lo) lo = step;
    if (t - t0 >= 10) {
        fprintf(stderr, "[speed] %.1f fps, game time / real time: %.4f (the game's own estimate %.4f), steps %.1f to %.1f ms, %.1f a second not shown\n",
                n / (t - t0), b / (t - t0), a / (t - t0), lo * 1000, hi * 1000, (rsx_d3d12_presents_skipped() - skipped) / (t - t0));
        skipped = rsx_d3d12_presents_skipped(); a = b = hi = 0; lo = 9; n = 0; t0 = t;
    }
    if (own) return;
#endif
    ctx->fpr[1] = (double)(float)step;
}

/* Every frame waits one vblank: before() decides. (The game passes the time step here; as that is measured above, a
 * single slow frame would make all the next ones slow.) */
void func_00408CBC(ppu_context* ctx) { ctx->fpr[1] = .001; func_00408CBC_lifted(ctx); }
