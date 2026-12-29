/* The renderer's list of shader-constant jobs has two users: func_004155D4 adds a job, func_004152B0 (end of the frame)
 * waits for all of them and starts the list again from empty. Nothing in the game keeps them apart: a job added by another
 * thread during the restart got its entry, but the restart then put the list's count back to 0. No SPU ever saw that job
 * and the next wait for it never ended (a freeze while a level loads). One at a time here. */
#include "lair.h"
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include "tune.h"

void func_004155D4_lifted(ppu_context* ctx);
void func_004152B0_lifted(ppu_context* ctx);

static SRWLOCK s_lock = SRWLOCK_INIT;

/* func_004155D4 sleeps 100 us at a time until the oldest job's done flag (slot + 0x60) is set, without end. When every job
 * of the list has been taken and no SPU holds one, that flag will never come: after a second the job counts as done. One
 * object is drawn wrong for a frame then, instead of the game standing still. */
extern "C" void (*g_lv2_usleep_pre)(ppu_context* ctx, uint64_t* usec);
static thread_local bool s_waits; static thread_local uint32_t s_slot; static thread_local ULONGLONG s_since;
/* NextSynth fills one 256-sample block for each consumed ring index. At
 * 60 polls per second it normally submits three or four blocks together.
 * Poll twice as often to leave more room for a late job before the eight
 * indices wrap. Keep the guest's own 240 Hz busy-job retry and all other
 * sleeps intact. The sample cursor, not the poll, drives the callbacks. */
static void synth_wait(uint64_t* usec)
{
    static const bool faster = [] {
        const char* e = getenv("LAIR_SYNTH_POLL");
        return !e || *e != '0';
    }();
    static const bool trace = [] {
        const char* e = getenv("AUDIO_TIMING");
        return e && *e && *e != '0';
    }();
    const bool retry = *usec == 4166;
    if (faster && !retry) *usec = 8333;
    if (!trace) return;
    using clock = std::chrono::steady_clock;
    static thread_local clock::time_point last;
    static thread_local unsigned retries, polls;
    const auto now = clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - last).count();
    if (retry) ++retries;
    ++polls;
    if (polls == 1 || ms > 22 || (retries && !retry) || retries == 4 || polls % 1200 == 0)
        fprintf(stderr, "[synth] poll %u, interval %.2f ms, retries %u, next sleep %llu us\n",
                polls, polls > 1 ? ms : 0., retries, (unsigned long long)*usec);
    if (!retry) retries = 0;
    last = now;
}
static void waits(ppu_context* ctx, uint64_t* usec)
{
    if ((uint32_t)ctx->lr == 0x00753CB4 && (*usec == 16666 || *usec == 4166))
        synth_wait(usec);
    if (!s_waits) return;
    const uint32_t ring = g_r32(0xB532D0), q = g_r32(0xB532CC), list = q ? g_r32(q + 4) : 0;
    if (!ring || !list) return;
    const uint32_t n = g_r32(ring), tail = g_r32(ring + 4); uint32_t slot = 0;
    for (uint32_t i = 0; i < n && i < 0x200 && !slot; i++) { const uint32_t a = ring + 0x10020 + ((tail + i) & 0x1FF) * 0x80; if (!g_r32(a + 0x60)) slot = a; }
    const uint32_t count = g_r32(list + 0x10); const ULONGLONG now = GetTickCount64();
    const bool idle = count >> 16 == (count & 0xFFFF) && (g_r32(list + 0x14) & g_r32(list + 0x18) & g_r32(list + 0x1C)) == 0xFFFFFFFFu;
    if (!slot || slot != s_slot || !idle) { s_slot = slot; s_since = now; return; }
    if (now - s_since < 1000) return;
    fprintf(stderr, "[jobs] slot %08X (list %08X, %u jobs) was never run: taken as done\n", slot, list, count >> 16);
    vm_write32(slot + 0x60, 1); s_slot = 0;
}
void lair_joblist_install(void) { g_lv2_usleep_pre = waits; }
static void one_at_a_time(ppu_context* ctx, void (*fn)(ppu_context*), [[maybe_unused]] const char* what)
{
#ifdef LAIR_DEV
    static volatile DWORD last; static volatile LONG met, threads; const DWORD me = GetCurrentThreadId();
    if (!TryAcquireSRWLockExclusive(&s_lock)) {
        const LONG n = InterlockedIncrement(&met); if (n <= 5 || n % 1000 == 0) { printf("[jobs] %ld: %s came while another thread was at the list\n", n, what); fflush(stdout); }
        AcquireSRWLockExclusive(&s_lock);
    }
    if (last && last != me && InterlockedIncrement(&threads) == 1) { printf("[jobs] the list has more than one thread\n"); fflush(stdout); }
    last = me;
#else
    AcquireSRWLockExclusive(&s_lock);
#endif
    s_waits = true; s_slot = 0;
    fn(ctx);
    s_waits = false;
    ReleaseSRWLockExclusive(&s_lock);
}
void func_004155D4(ppu_context* ctx) { one_at_a_time(ctx, func_004155D4_lifted, "a new job"); }
/* func_00415C3C: takes the list down and makes it anew (a film hands over to flight, a level begins), also from another
 * thread than the one that adds jobs. This was the freeze of asylia_2: three jobs counted by the program, none in the list. */
void func_00415C3C_lifted(ppu_context* ctx);
void func_00415C3C(ppu_context* ctx) { one_at_a_time(ctx, func_00415C3C_lifted, "a new list"); }
void func_004152B0(ppu_context* ctx) { one_at_a_time(ctx, func_004152B0_lifted, "the restart"); }

/* The two lists of geometry jobs (renderer + 0x3114, 40 bytes each) take turns, a frame each. func_004C29EC starts a frame's
 * list again and jobs are added to it at once, but func_004C2860 gives the SPUs their output buffers back, and raises the
 * list's ready count, only when the frame is complete. An SPU still in the job manager from the list's last turn sees the
 * new jobs at once: it ran them before the buffers were given back, and its next job waited for room that the RSX could
 * free only after that same job (the freeze of stables). On the console the SPU has left within microseconds; here Windows
 * can keep its thread waiting for milliseconds. So the list starts again only when no SPU has it any more. */
extern "C" int spurs_workload_users(uint32_t spurs, uint32_t wid, uint32_t* ready);
static int frame_list(uint32_t queue)                                  /* 0 or 1, -1 = another list */
{
    const uint32_t r = g_r32(0x10319D7C), d = queue - (r + 0x3114);
    return r && (d == 0 || d == 40) ? (int)(d / 40) : -1;
}
#ifdef LAIR_DEV
static std::atomic<uint32_t> s_kicks, s_early;
static void early_jobs(uint32_t queue)                                 /* at the end of a frame, before its buffers are given back */
{
    const int i = frame_list(queue); if (i < 0) return;
    const uint32_t list = g_r32(g_r32(0x10319D7C) + 0x3114 + (i ^ 1) * 40 + 4), count = list ? g_r32(list + 0x10) : 0;
    ++s_kicks; if (!(count & 0xFFFF)) return;
    const uint32_t n = ++s_early;
    if (n <= 20 || n % 100 == 0) fprintf(stderr, "[jobs] frame %u: %u of %u geometry jobs were taken before the frame was complete (%u such frames)\n", s_kicks.load(), count & 0xFFFF, count >> 16, n);
}
#endif
static void list_left(uint32_t queue)
{
#ifdef LAIR_DEV
    static const bool off = [] { const char* e = getenv("LAIR_LIST_GATE"); return e && *e == '0'; }(); if (off) return;
#endif
    if (frame_list(queue) < 0) return;
    const uint32_t spurs = g_r32(queue), wid = g_r32(queue + 0x10); uint32_t ready = 0; ULONGLONG since = 0;
    LARGE_INTEGER a, b, f; QueryPerformanceCounter(&a); int users = 0;
    for (uint32_t spins = 0; (users = spurs_workload_users(spurs, wid, &ready)) > 0 || (users == 0 && ready); spins++) {
        const ULONGLONG now = GetTickCount64(); if (!since) since = now;
        if (now - since > 1000) { fprintf(stderr, "[jobs] %d SPUs still have list %08X (ready count %u): going on\n", users, g_r32(queue + 4), ready); break; }
        if (spins < 64) _mm_pause(); else if (spins < 256) SwitchToThread(); else Sleep(0);
    }
#ifdef LAIR_DEV
    static std::atomic<uint32_t> n, waited; static std::atomic<uint64_t> us, worst;
    QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f); const uint64_t t = (uint64_t)(b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart;
    if (since) { ++waited; us += t; if (t > worst) worst = t; }
    if (++n % 3000 == 0) fprintf(stderr, "[jobs] %u frame lists, %u waited for an SPU to leave: %llu us in all, worst %llu us\n", n.load(), waited.load(), (unsigned long long)us.load(), (unsigned long long)worst.load());
#endif
}

/* func_00820304(queue): starts any job list again from empty. The header says how many entries were added (+0x10) and how
 * many were taken (+0x12). The game sets "taken" to 0 first and "added" after it; in between the list looks full with
 * nothing taken. An SPU that still has the entries of the list's start in its local store could take entry 0 then: the
 * list goes on with 0 added and 1 taken, and its first job never runs. Seen once in asylia_2 in that state. Both numbers go
 * in one store here; see also spu_line_commit and spu_joblist_look in the SDK's spu_channels.c. */
void func_00820304_lifted(ppu_context* ctx);
void func_00820304(ppu_context* ctx)
{
    const uint32_t queue = (uint32_t)ctx->gpr[3], list = g_r32(queue + 4), size = g_r32(queue + 8);
    list_left(queue);
    g_w32(queue + 0x24, 0);
    memset(vm_base + list + 0x20, 0, 0x60 + (size > 12 ? (size - 12) / 16 : 0) * 128);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    vm_write32(list + 0x14, 0xFFFFFFFFu); vm_write32(list + 0x18, 0xFFFFFFFFu); vm_write32(list + 0x1C, 0xFFFFFFFFu);
    std::atomic_thread_fence(std::memory_order_seq_cst);
#ifdef LAIR_DEV
    static std::atomic<uint32_t> restarts, broken; if (++restarts % 500 == 0) { printf("[jobs] %u restarts\n", restarts.load()); fflush(stdout); }
    if (const float gap = TUNE("resetgap", 0)) {                       /* the game's own order, with that many microseconds in between (-1 = none) */
        *(volatile uint16_t*)(vm_base + list + 0x12) = 0;
        LARGE_INTEGER a, b, f; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
        if (gap > 0) do QueryPerformanceCounter(&b); while ((double)(b.QuadPart - a.QuadPart) * 1e6 < gap * (double)f.QuadPart);
        *(volatile uint16_t*)(vm_base + list + 0x10) = 0;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const uint32_t now = g_r32(list + 0x10);
        if (now) { const uint32_t n = ++broken; if (n < 10 || n % 100 == 0) { printf("[jobs] restart %u of list %08X, gap %.0f us: broken, added/taken = %08X (%u so far)\n", restarts.load(), list, gap, now, n); fflush(stdout); } }
        return;
    }
#endif
    vm_write32(list + 0x10, 0);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

/* func_0081F49C(queue): waits, spinning, until all jobs of a list are done: the lowest of "taken" (+0x12) and the six tickets
 * has reached the number added (queue + 0x24). The same wait, but not without end when the list has fewer jobs than that
 * and nobody works on it. */
void func_0081F49C_lifted(ppu_context* ctx);
void func_0081F49C(ppu_context* ctx)
{
    const uint32_t queue = (uint32_t)ctx->gpr[3], list = g_r32(queue + 4); ULONGLONG since = 0; uint32_t spins = 0;
#ifdef LAIR_DEV
    early_jobs(queue);
#endif
    for (;;) {
        const uint32_t want = g_r32(queue + 0x24) & 0xFFFF, count = g_r32(list + 0x10); uint32_t done = count & 0xFFFF; bool idle = done == count >> 16;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (int i = 0; i < 6; i++) { const uint32_t t = g_r32(list + 0x14 + (i & ~1) * 2) >> (i & 1 ? 0 : 16) & 0xFFFF; if (t != 0xFFFF) idle = false; if (t < done) done = t; }
        if (done >= want) return;
        _mm_pause(); if (++spins % 4096) continue;
        const ULONGLONG now = GetTickCount64(); if (!idle || !since) since = now;
        if (now - since > 1000) { fprintf(stderr, "[jobs] list %08X has %u jobs, %u were expected: going on\n", list, count >> 16, want); g_w32(queue + 0x24, count >> 16); return; }
        SwitchToThread();
    }
}

/* Shader warm-up: after a level has loaded, the render thread draws every shader on a list once (func_00523EE8). The list
 * is a copy of the game's list of all shaders, made by whichever thread finished reading the level's file. A shader that is
 * destroyed first blanks its entry in the copy and leaves the list of all shaders only later, with nothing to keep the
 * other threads out: a copy made in between, or an entry already taken for drawing, is a dead shader. The warm-up then drew
 * freed memory (calls through null, frames of nine seconds). Here one lock covers making, destroying, copying and warming
 * up. Each wait has an end, in case two of them ever need each other. */
static std::recursive_timed_mutex s_shaders;
static std::atomic<uint32_t> s_shader_job{0};      /* who holds it, for the log */
static void shader_job(ppu_context* ctx, void (*fn)(ppu_context*), uint32_t id)
{
    const bool on = TUNE("shaderlock", 1) != 0; bool lock = s_shaders.try_lock();
    if (!lock) {
        const uint32_t other = s_shader_job; const ULONGLONG t = GetTickCount64();
        if (on) lock = s_shaders.try_lock_for(std::chrono::seconds(2));
#ifdef LAIR_DEV
        static std::atomic<int> n{0}; if (n++ < 200) fprintf(stderr, "[shader] %08X met %08X, %s after %llu ms\n", id, other, on ? lock ? "went on" : "GAVE UP" : "no lock", GetTickCount64() - t);
#endif
    }
    const uint32_t before = lock ? s_shader_job.exchange(id) : 0;
    fn(ctx);
    if (lock) { s_shader_job = before; s_shaders.unlock(); }
}
void func_00523EE8_lifted(ppu_context* ctx);
/* Before the warm-up goes on, every entry still to come is looked at: what is no living shader (its two class pointers, a
 * callback in the program's own function table, a sensible count) is blanked, as the game does with a destroyed one. */
static void warm_up(ppu_context* ctx)
{
    const uint32_t list = (uint32_t)ctx->gpr[3], a = g_r32(list), n = g_r32(list + 4), cls = g_r32(0xB5F1BC - 0x7FC4);
    if (a && n < 0x4000 && TUNE("shadercheck", 1) != 0) for (uint32_t i = g_r32(list + 0x1C); i < n; i++) {
        const uint32_t s = g_r32(a + i * 4); if (!s) continue;
        const uint32_t call = g_r32(s + 0x128);
        if (g_r32(s) == cls && g_r32(s + 8) == cls + 0x18 && g_r32(s + 0x11C) < 0x1000 && (!call || (call >= 0xB30000 && call < 0xBA4000))) continue;
        const uint32_t all = g_r32(0xB5F1BC - 0x7FC0), b = g_r32(all), m = g_r32(all + 4); bool listed = false;
        for (uint32_t k = 0; k < m && k < 0x4000; k++) listed |= g_r32(b + k * 4) == s;
        fprintf(stderr, "[shader] entry %u of %u is no shader: %08X (%08X %08X, count %X, callback %08X), %s the list of all %u: left out\n", i, n, s,
                g_r32(s), g_r32(s + 8), g_r32(s + 0x11C), call, listed ? "still in" : "not in", m);
        vm_write32(a + i * 4, 0);
    }
    func_00523EE8_lifted(ctx);
}
void func_00523EE8(ppu_context* ctx) { shader_job(ctx, warm_up, 0x00523EE8); }
void func_00523A90_lifted(ppu_context* ctx);
void func_00523A90(ppu_context* ctx) { shader_job(ctx, func_00523A90_lifted, 0x00523A90); }
void func_00524340_lifted(ppu_context* ctx);
void func_00524340(ppu_context* ctx) { shader_job(ctx, func_00524340_lifted, 0x00524340); }
void func_00526620_lifted(ppu_context* ctx);
void func_00526620(ppu_context* ctx) { shader_job(ctx, func_00526620_lifted, 0x00526620); }
void func_00526840_lifted(ppu_context* ctx);
void func_00526840(ppu_context* ctx) { shader_job(ctx, func_00526840_lifted, 0x00526840); }
void func_00526CF4_lifted(ppu_context* ctx);
void func_00526CF4(ppu_context* ctx) { shader_job(ctx, func_00526CF4_lifted, 0x00526CF4); }
void func_00526F48_lifted(ppu_context* ctx);
void func_00526F48(ppu_context* ctx) { shader_job(ctx, func_00526F48_lifted, 0x00526F48); }
