/* Frame rate: the original's own variable-rate frame queue, on the real clock.
 *
 * The game counts time in vblanks. For each frame its renderer estimates how many the work took, averages the last 15,
 * uses that as the time step of the whole game and shows the frame for just as long. On the console a vblank is 1/60 s,
 * so nothing is ever faster than 60 or finer than steps of 16.7 ms.
 *
 * Here a vblank is a millisecond, which only sets how often the queue is looked at. When a frame may be shown is decided
 * by the clock and the frame limit (counting vblanks would lose time: those that pass while the reader is drawing arrive
 * as one), and the time step follows the clock.
 *
 * Three frames are under way at once: the main thread simulates one, the render thread writes the commands of the one
 * before, and the RSX reader draws a third, which it may begin when the one before that is shown.
 *
 * Queue: +24 lock, +30 frames of 0x30 bytes (+0 state, +4 vblanks to wait), +130 vblanks since the last frame was shown,
 * +138 time of the last vblank, +140 f32 length of a vblank in ms, +148 four f32 time steps waiting (+158 how many),
 * +188 fewest and +18C most vblanks a frame may count, +190 the last 15 counts (+208 how many, +20C next, +210 their sum). */
#include "lair.h"
#include "tune.h"
#include "settings.h"
#include "rsx_present_pace.h"
#include <windows.h>
#include <math.h>
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>

void func_00408B08_lifted(ppu_context* ctx);       /* (queue) -> f1: the next time step in seconds */
void func_00408CBC_lifted(ppu_context* ctx);       /* (queue, seconds): show the frame being built that long after the last */
void func_00409D14_lifted(ppu_context* ctx);       /* vblank: (&{?, queue}) shows the next frame if it is ready and due */
void func_00409FA0_lifted(ppu_context* ctx);       /* the GPU has finished a frame: (queue), the same */
void func_004088B0(ppu_context* ctx);              /* (queue) forget the last counts */
void func_004094C4_lifted(ppu_context* ctx);       /* render thread: the commands of a frame are complete; waits until the one before is drawn */
void func_004624B8_lifted(ppu_context* ctx);       /* main thread, once a frame: reads the controllers */
void func_00546C50_lifted(ppu_context* ctx);       /* main thread: hands the simulated frame to the render thread */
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

static double s_due;                                /* when the next frame may be shown */
static volatile double s_shown;                     /* when the last one was */
static volatile double s_pace;                      /* the usual time between two; 0: not known yet */
static volatile LONG s_new_pace;                    /* counts the changes to another frame rate */
static volatile LONG s_steady;                      /* the limit or the screen sets the pace, not the work: the PC has time to spare */
static volatile double s_screen_wait;               /* where it is the screen: how much of the RESERVE the reader's wait for it is taken to cover (not measured) */

/* A frame is shown. One long or short frame must not count as another frame rate, so the middle three of the last five
 * are followed, and at once where all five say the same. After loading the last known rate is taken to go on. */
static void shown(double t)
{
    static double last[5]; static unsigned n; static bool fresh = true;
    const double d = t - s_shown; s_shown = t;
    if (d > .25) { fresh = true; return; }          /* loading */
    if (fresh) for (double& x : last) x = s_pace ? s_pace : d;
    fresh = false; last[n++ % 5] = d;
    double s[5]; std::copy(last, last + 5, s); std::sort(s, s + 5);
    const double mid = (s[1] + s[2] + s[3]) / 3, pace = s_pace;
    if (!pace || (s[4] < s[0] * 1.3 && (mid > pace * 1.3 || mid < pace / 1.3))) { s_pace = mid; InterlockedIncrement(&s_new_pace); }
    else s_pace = pace + (mid - pace) * .125;
}

/* Frames in the queue that are not shown yet. */
static int waiting(uint32_t queue)
{
    const uint32_t n = g_r32(queue + 0xF0); int w = 0;
    for (uint32_t i = 0; i < n && i < 4; i++) { const uint32_t state = g_r32(queue + 0x30 + i * 0x30); w += state == 1 || state == 2; }
    return w;
}

/* Seconds between two frames, 0 = as soon as they are ready. With V-Sync, a limit at the screen's own rate or above is
 * left to the screen, as two clocks that nearly agree drop or repeat a frame every few seconds; ours then only keeps a
 * little above it, for when the screen does not hold the game back (another program in front, the monitor asleep).
 * Where ours sets the pace, the runtime evens out the presents too: what is timed here is when a frame may be drawn, and
 * the drawing takes a different time for each. Not in exclusive full screen, where the RSX reader itself would wait. */
static double interval(double t)
{
    const int limit = lair_fps_limit(); const double hz = lair_set[S_VSYNC] ? refresh_rate(t) : 0;
    const bool screen = hz > 0 && (limit <= 0 || limit > hz - 1.5), ours = limit > 0 && !screen;
    rsx_present_pace_period(ours ? 1.0 / limit : 0); rsx_present_pace_enable(ours && lair_set[S_DISPLAY] != 2);
    const double off = s_pace * (screen ? hz : ours ? limit : 0);                         /* 1: exactly at that pace */
    s_steady = off > 0 && off < 1.04; s_screen_wait = screen && off > .985 && off < 1.04 ? fmin(.35 / hz, .006) : 0;
    return limit <= 0 ? 0 : 1.0 / (screen ? hz * 1.03 : limit);
}

/* Around the two places that show a frame: the count they compare with the frame's wait (1) says "not yet" or "now". */
static bool before(uint32_t queue)
{
    const bool due = now() >= s_due; g_w32(queue + 0x130, due ? 2 : 0); return due;
}
static void after(uint32_t queue, bool due)
{
    if (!due || g_r32(queue + 0x130) != 1) return;  /* it starts again from 1 when a frame is shown */
    const double t = now(); shown(t);
    const double i = interval(t); s_due += i; if (s_due < t - i * .5 || !i) s_due = t + i * .5;      /* a little late: the next is on time again */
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
 * display, another program) would slow the game down, so the sum of the steps is held to the real clock: to the moment
 * each frame is likely to be shown. Counted like that, a delay the frames under way hide from the player does not
 * change the steps. What he sees is made up for gently, but a single long one at once: a world that runs fast for half a
 * second is worse than a jump after the picture stood still anyway. Many short ones, as when a heavy scene misses every
 * third refresh of the screen, may add up to as much, but there the picture never stood still. */
static double correct(uint32_t queue, double dt)
{
    static double last, due, owed, behind; static LONG pace_of; static bool at_once;
    const double t = now(), real = t - last, pace = s_pace, at = fmax(s_shown + (waiting(queue) + 1) * pace, t), passed = at - due;
    const LONG changed = s_new_pace; const bool another = changed != pace_of; last = t; due = at; pace_of = changed;
    if (real > .25 || !pace) { owed = behind = 0; at_once = false; return dt > .1 || dt <= 0 ? 1 / 60. : dt; }        /* loading, a film: no catching up */
    owed = another ? pace : owed + passed;          /* the frames under way still had the old steps: not a delay */
    at_once = !another && owed > pace * 1.5 && (at_once || passed > pace * 2 + .035);     /* until it is paid: a step is limited */
    double step = at_once ? owed : pace + (owed - pace) * .08;     /* the usual, pulled gently towards the truth */
    if (step > .1) step = .1; if (step < 0) step = 0;
    owed -= step; if (owed > .1) owed = .1; if (owed < -.1) owed = -.1;
    /* What is let go above must not add up: it comes back too slowly to be seen. */
    behind += real - step; if (behind > .5) behind = .5; if (behind < -.5) behind = -.5;
    const double back = fmax(-.02 * pace, fmin(behind * .02, .02 * pace));
    double out = step + back;
    if (out < 0.0) out = 0.0;
    behind -= (out - step);
    return out;
}

/* ---- input delay ---------------------------------------------------------------------------------------------------
 *
 * With a frame limit the PC is done with each frame long before its turn, and the game fills the time by working ahead:
 * the controllers are read three frames before the picture they steer. So the main thread waits before it reads them, as
 * long as the frame can still be complete one RESERVE before the reader may draw it, going by the slowest frames of the
 * last seconds. After a slow frame, and wherever the PC has no time to spare, there is no wait. Where the screen sets the
 * pace, part of the RESERVE is left to the reader's wait for it, as the frames queued there already add to the delay. */
#define RESERVE 16                                  /* ms; what a sudden slow frame may take longer before it is seen */

static volatile LONG s_queue, s_building;           /* the queue; a frame's commands are being written */
static volatile double s_simulate = .05, s_build = .05;        /* seconds the two threads need for a frame at worst */
static double s_read_at, s_build_at;
#ifdef LAIR_DEV
static volatile double s_lead; static volatile LONG s_leads;   /* how long before its frame may be drawn the input was read */
#endif

static void slowest(volatile double& worst, double took)
{
    if (took > .1) took = .1; const double w = worst; worst = took > w ? took : w + (took - w) * .01;
}

/* When the reader may draw the frame that is about to be simulated: when the one before it is shown. */
static double draw_time(uint32_t queue) { return s_shown + (waiting(queue) + s_building) * s_pace; }

void func_004624B8(ppu_context* ctx)
{
    static const HANDLE timer = [] {
        HANDLE h = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        return h ? h : CreateWaitableTimerW(NULL, FALSE, NULL);
    }();
    const uint32_t queue = (uint32_t)s_queue;
    if (timer && queue && s_steady && lair_in_play()) {
        const double need = s_simulate + s_build + TUNE("reserve", RESERVE) * .001 - s_screen_wait, end = now() + .1;
        for (;;) {                                  /* looked at again every millisecond: a frame shown late changes it */
            const double t = now(), left = fmin(draw_time(queue) - need, end) - t; if (left < .0002) break;
            LARGE_INTEGER in; in.QuadPart = -(LONGLONG)(fmin(left, .001) * 1e7);
            if (!SetWaitableTimer(timer, &in, 0, NULL, NULL, FALSE) || WaitForSingleObject(timer, 20)) break;
        }
#ifdef LAIR_DEV
        s_lead = s_lead + (draw_time(queue) - now()); s_leads = s_leads + 1;
#endif
    }
    s_read_at = now(); func_004624B8_lifted(ctx);
}

void func_00546C50(ppu_context* ctx) { slowest(s_simulate, now() - s_read_at); func_00546C50_lifted(ctx); }
void func_004094C4(ppu_context* ctx) { slowest(s_build, now() - s_build_at); func_004094C4_lifted(ctx); s_building = 0; }

void func_00408B08(ppu_context* ctx)
{
#ifdef LAIR_DEV
    if (const float slow = TUNE("rslow", 0)) Sleep((DWORD)slow);
#endif
    const uint32_t queue = (uint32_t)ctx->gpr[3]; static uint32_t to;
    if (to != queue) {
        to = queue; s_queue = (LONG)queue; g_wf(queue + 0x140, 1.0f); g_w32(queue + 0x188, 1); g_w32(queue + 0x18C, 250);
        GuestCall c(ctx); func_004088B0(&c);
    }
    func_00408B08_lifted(ctx);
    const double guess = ctx->fpr[1], step = correct(queue, guess); s_build_at = now(); s_building = 1;
#ifdef LAIR_DEV
    static const bool own = getenv("LAIR_DT") && *getenv("LAIR_DT") == '0';
    static double t0, a, b, hi, lo = 9; static int n; static unsigned skipped; const double t = now(); if (!t0) t0 = t;
    a += guess; b += step; n++; if (step > hi) hi = step; if (step < lo) lo = step;
    if (t - t0 >= 10) {
        fprintf(stderr, "[speed] %.1f fps, game time / real time: %.4f (the game's own estimate %.4f), steps %.1f to %.1f ms, %.1f a second not shown, input read %.1f ms before the drawing\n",
                n / (t - t0), b / (t - t0), a / (t - t0), lo * 1000, hi * 1000, (rsx_d3d12_presents_skipped() - skipped) / (t - t0),
                s_leads ? s_lead / s_leads * 1000 : 0);
        skipped = rsx_d3d12_presents_skipped(); a = b = hi = 0; lo = 9; n = 0; t0 = t; s_lead = 0; s_leads = 0;
    }
    if (own) return;
#endif
    ctx->fpr[1] = (double)(float)step;
}

/* Every frame waits one vblank: before() decides. (The game passes the time step here; as that is measured above, a
 * single slow frame would make all the next ones slow.) */
void func_00408CBC(ppu_context* ctx) { ctx->fpr[1] = .001; func_00408CBC_lifted(ctx); }
