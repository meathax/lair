/* How the dragon answers the stick.
 *
 * The game turns the stick into a target direction at once, but moves the body towards it with torques on a rigid body:
 * a spring that trails the target by a third of a second, on axes that are not the body's own, so that the roll into a
 * turn first swings the nose the wrong way. Here the body's spin is set directly from the same targets each frame: it
 * turns as fast as the target does and closes any difference quickly, without overshoot. Collisions still act on the
 * body, since the spin starts from what the physics left. */
#include "lair.h"
#include "settings.h"
#include "tune.h"
#include "camera.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>

void func_0017F63C_lifted(ppu_context* ctx);

#ifdef LAIR_DEV
#ifdef LAIR_PGO_GEN
extern "C" int __llvm_profile_write_file(void);
#endif
float lair_tune(const char* name, float value)
{
    static struct { char name[32]; float v; } t[128]; static int n; static ULONGLONG at; static CRITICAL_SECTION cs; static LONG once;
    if (!InterlockedCompareExchange(&once, 1, 0)) { InitializeCriticalSection(&cs); once = 2; }
    while (once != 2) Sleep(0);
    EnterCriticalSection(&cs);
    if (GetTickCount64() - at > 500) {
        at = GetTickCount64(); n = 0;
        if (FILE* f = fopen("tune.txt", "r")) { while (n < 128 && fscanf(f, "%31s %f", t[n].name, &t[n].v) == 2) n++; fclose(f); }
#ifdef LAIR_PGO_GEN      /* "pgodump N" (counting up) writes the profile so far to LLVM_PROFILE_FILE */
        static float dumped; for (int i = 0; i < n; i++) if (!strcmp(t[i].name, "pgodump") && t[i].v > dumped) { dumped = t[i].v; fprintf(stderr, "[pgo] written: %d\n", __llvm_profile_write_file()); }
#endif
    }
    for (int i = 0; i < n; i++) if (!strcmp(t[i].name, name)) { value = t[i].v; break; }
    LeaveCriticalSection(&cs);
    return value;
}
#endif

static volatile LONG64 s_clock = 100000;
unsigned long long lair_ms(void) { return (unsigned long long)s_clock; }

static float wrap(float a) { while (a > 3.14159265f) a -= 6.28318531f; while (a < -3.14159265f) a += 6.28318531f; return a; }
static const float BANK_PITCH = -.025f;              /* the nose rises a little in a bank */
static float limit(float v, float m) { return v < -m ? -m : v > m ? m : v; }

/* A value of the level's flight settings, changed once; a level that loads its own again gets changed again. */
static void scaled(uint32_t ea, float factor)
{
    /* A level can get a new settings address on every visit. Keep the original
     * for each address so returning to an old one never compounds the scale. */
    struct Rate { float ours, base; };
    static std::unordered_map<uint32_t, Rate> rates;
    Rate& rate = rates[ea];
    const float v = g_rf(ea);
    if (v != rate.ours) rate.base = v;
    rate.ours = rate.base * factor; g_wf(ea, rate.ours);
}

/* func_0017F63C(flight controller, &, &): steering, thrust and drag of one frame.
 * Controller: +24 settings, +80 geometry, +90 pitch, yaw, roll, +A0 their rates, +110 the spring's accelerations,
 * +130 time step, +4F0 target pitch, yaw, roll, +500 rates of the target pitch and yaw, +520 the rigid body, +574 state. */
void func_0017F63C(ppu_context* ctx)
{
    const uint32_t c = (uint32_t)ctx->gpr[3], tune = g_r32(c + 0x24);
    static float set[3]; static uint32_t who; static float keep = 1;
    const uint32_t inst = g_r32(c + 0x524);
    const uint32_t body = inst ? g_r32(inst + 0x20) + g_r32(inst + 0xDC) * 0x2D0 : 0;
    float w0[3] = {};
    if (body) for (int i = 0; i < 3; i++) w0[i] = g_rf(body + 0xA0 + 4 * i);
    const bool own = lair_set[S_CONTROLS] != 0;
    if (tune) {
        scaled(tune + 0xEC, own ? TUNE("yaw", 1.4f) * lair_set[S_TURN_SPEED] / 100 : 1);
        scaled(tune + 0xDC, own ? TUNE("pitch", 1.2f) * lair_set[S_TURN_SPEED] / 100 : 1);
    }
    const ppu_context in = *ctx;
    func_0017F63C_lifted(ctx);
    lair_flight_seen(c);
    static ULONGLONG last; const ULONGLONG now = GetTickCount64(); InterlockedAdd64(&s_clock, now - last < 100 ? (LONG64)(now - last) : 100); last = now;
    const float dt = g_rf(c + 0x130); const uint32_t state = g_r32(c + 0x574);
#ifdef LAIR_DEV
    static uint32_t was = 99; if (state != was) { printf("[flight] state %u -> %u\n", was, state); fflush(stdout); was = state; }
#endif
    if (!own || !body || dt <= 0 || TUNE("steer", 1) == 0) { who = 0; return; }

    /* What the physics takes from the spin within a frame (air drag), found by comparing. */
    if (who == c) {
        const float a = set[0] * set[0] + set[1] * set[1] + set[2] * set[2], b = set[0] * w0[0] + set[1] * w0[1] + set[2] * w0[2];
        if (a > .04f && b > 0) { const float k = b / a; if (k > .4f && k < 1.05f) keep += (k - keep) * .1f; }
    }
    const float pitch = g_rf(c + 0x90), yaw = g_rf(c + 0x94), roll = g_rf(c + 0x98);
    const float cp = cosf(pitch), sp = sinf(pitch), cy = cosf(yaw), sy = sinf(yaw);
    /* the spin now, as rates of pitch, yaw and roll */
    const float right[3] = { cy, 0, -sy }, fwd[3] = { sy * cp, -sp, cy * cp };
    const float rp = w0[0] * right[0] + w0[2] * right[2];
    const float wf = w0[0] * fwd[0] + w0[1] * fwd[1] + w0[2] * fwd[2], wy = w0[1];
    const float d = cp * cp > .02f ? cp * cp : .02f;                  /* w.y = ry - sp rr, w.f = rr - sp ry */
    const float ry = (wy + sp * wf) / d, rr = wf + sp * ry;

    /* How fast the targets move. Letting go of the stick stops them at once, a moment ahead of the body: they are put
     * where the body comes to rest by itself, so that it does not swing back. */
    static float tp0, ty0; static bool held_p, held_y;
    const bool on_p = fabsf(g_rf(c + 0x418)) > .02f, on_y = fabsf(g_rf(c + 0x424)) > .02f;
    float tp = g_rf(c + 0x4F0), ty = g_rf(c + 0x4F4);
    float vp = who == c ? wrap(tp - tp0) / dt : 0, vy = who == c ? wrap(ty - ty0) / dt : 0;
    if (fabsf(vp) > 6) vp = 0;
    if (fabsf(vy) > 6) vy = 0;
    if (who == c && state == 0) {
        const float coast = TUNE("coast", .05f);
        if (held_y && !on_y) { ty = wrap(yaw + ry * coast); vy = 0; g_wf(c + 0x4F4, ty); }
        if (held_p && !on_p) { tp = pitch - fabsf(roll) * BANK_PITCH + rp * coast; vp = 0; g_wf(c + 0x4F0, tp); }
        /* Level flight again after a moment without a push: gently, and slower the closer it is. */
        static float idle; idle = on_p ? 0 : idle + dt;
        if (lair_set[S_AUTO_LEVEL] && !lair_camera_steers() && idle > TUNE("lvwait", .5f)) {
            const float ease = (idle - TUNE("lvwait", .5f)) / TUNE("lvease", 1.0f), most = TUNE("lvrate", .5f) * (ease < 1 ? ease : 1);
            const float step = limit(-tp * TUNE("lvk", 1.6f), most); tp += step * dt; vp = step; g_wf(c + 0x4F0, tp);
        }
    }
    held_p = on_p; held_y = on_y; tp0 = tp; ty0 = ty;

    const float K = TUNE("k", 12), S = 1 - expf(-dt * TUNE("smooth", 25));
    const float ep = wrap(tp + fabsf(roll) * BANK_PITCH - pitch), ey = wrap(ty - yaw), er = wrap(g_rf(c + 0x4F8) - roll);
    float np = limit(vp + K * ep, TUNE("pmax", 2.4f));
    float ny = limit(vy + K * ey, TUNE("ymax", 3.0f));
    np = rp + (np - rp) * S; ny = ry + (ny - ry) * S;
    /* the roll is a critically damped spring: it eases into the bank and out of it */
    const float kr = TUNE("rollk", 9);
    float nr = rr + (kr * kr * er - 2 * kr * rr) * dt; nr = limit(nr, 7);

    const float w[3] = { ny * 0 + np * right[0] + nr * fwd[0], ny + nr * fwd[1], np * right[2] + nr * fwd[2] };
    const uint32_t v = (uint32_t)in.gpr[1] - 0x400;
    for (int i = 0; i < 3; i++) { set[i] = w[i] / keep; g_wf(v + 4 * i, set[i]); g_wf(c + 0x110 + 4 * i, 0); }
    g_w32(v + 12, 0);
    GuestCall turn(&in); turn.gpr[1] -= 0x600; turn.gpr[3] = c + 0x520; turn.gpr[4] = v;
    func_0035D7D8(&turn);
    who = c;
#ifdef LAIR_DEV
    static ULONGLONG at; if (TUNE("flog", 0) && GetTickCount64() - at > 100) { at = GetTickCount64();
        printf("[flight] st %u dt %.1f keep %.3f | err p %.2f y %.2f r %.2f | rate %.2f %.2f %.2f -> %.2f %.2f %.2f\n", state, dt * 1000, keep, ep, ey, er, rp, ry, rr, np, ny, nr); fflush(stdout); }
#endif
}
