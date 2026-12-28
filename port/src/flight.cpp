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
#include "host_input.h"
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
extern "C" volatile int g_spu_rc_mode;
float lair_tune(const char* name, float value)
{
    static struct { char name[32]; float v; } t[128]; static int n; static ULONGLONG at; static CRITICAL_SECTION cs; static LONG once;
    if (!InterlockedCompareExchange(&once, 1, 0)) { InitializeCriticalSection(&cs); once = 2; }
    while (once != 2) Sleep(0);
    EnterCriticalSection(&cs);
    if (GetTickCount64() - at > 500) {
        at = GetTickCount64(); n = 0;
        if (FILE* f = fopen("tune.txt", "r")) { while (n < 128 && fscanf(f, "%31s %f", t[n].name, &t[n].v) == 2) n++; fclose(f); }
        g_spu_rc_mode = 0; for (int i = 0; i < n; i++) if (!strcmp(t[i].name, "rcmode")) g_spu_rc_mode = (int)t[i].v;   /* 1: the SPU programs' plain form, to time the two */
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
        /* Full stick turns 100 degrees a second, up to 15 % more when slow, and climbs and dives 72 -- in every way of flying.
         * The game has its own numbers for each: free flight (0) adds 30 x stick^2 by itself, the brake (3) does not, a dive
         * steeper than 35 degrees (7) has a pair of its own. State 8 is the slam into the ground: left alone. */
        const uint32_t st = g_r32(c + 0x574); const float ts = lair_set[S_TURN_SPEED] / 100.0f, x = g_rf(c + 0x424), xx = x * x < 1 ? x * x : 1;
        float slow = (g_rf(c + 0xE0) - 60) / 60; slow = slow < 0 ? 0 : slow > 1 ? 1 : slow; slow = 1 - slow * slow * (3 - 2 * slow);
        const float g = ts * (st == 0 || st == 3 || st == 7 ? 1 + TUNE("slowturn", .15f) * slow : 1), yaw_ = TUNE("yaw", 1.4f), pitch_ = TUNE("pitch", 1.2f);
        scaled(tune + 0xEC, !own ? 1 : st == 0 ? yaw_ * g + .6f * (g - 1) * xx : st == 3 ? (yaw_ + .6f * xx) * g : yaw_ * ts);
        scaled(tune + 0xDC, own ? pitch_ * ts : 1); scaled(tune + 0xE4, own ? pitch_ * ts : 1);                       /* nose above, below the horizon */
        scaled(tune + 0x15C, own && st != 8 ? (yaw_ + .6f * xx) * g * (50 / 60.0f) : 1); scaled(tune + 0x158, own && st != 8 ? pitch_ * ts * (60 / 65.0f) : 1);
        scaled(tune + 0x20, own ? TUNE("couple", .4f) : 1);                                /* what a turn takes from the climb: a fifth of its rate, not half */
    }
    if (tune) scaled(tune + 0x28, own ? TUNE("turnstart", 2) : 1);               /* how quickly a turn builds up: input.cpp eases the stick already */
    const ppu_context in = *ctx;
    func_0017F63C_lifted(ctx);
    lair_flight_seen(c); lair_flight_hurt(c);
    static ULONGLONG last; const ULONGLONG now = GetTickCount64(); InterlockedAdd64(&s_clock, now - last < 100 ? (LONG64)(now - last) : 100);
    if (now - last > 600) who = 0;               /* the game skips this during scenes, pursuits and the air fight: angles from before are no measure */
    last = now;
    const float dt = g_rf(c + 0x130); const uint32_t state = g_r32(c + 0x574);
    /* Felt in the hands: the dash, and lighter the dodges and the half turn. */
    static uint32_t felt = 99; if (own && state != felt) { if (state == 0xA) lair_host_rumble_pulse(.55f, .35f, 280); else if (state == 0x12 || state == 0x13 || state == 0x14) lair_host_rumble_pulse(.2f, .35f, 170); }
    felt = state;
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

    /* The body follows the target like a critically damped spring: S sets how quickly, and the gain and the way it still
     * goes after the stick is let go follow from it. Only with exactly these two does it neither overshoot nor swing back. */
    const float SM = TUNE("smooth", 40), K = SM / 4, S = 1 - expf(-dt * SM);
    /* How fast the targets move. Letting go of the stick stops them at once, a moment ahead of the body: they are put
     * where the body comes to rest by itself, so that it does not swing back. */
    static float tp0, ty0; static bool held_p, held_y;
    const bool on_p = lair_stick.pitch || fabsf(g_rf(c + 0x418)) > .02f, on_y = lair_stick.turn || fabsf(g_rf(c + 0x424)) > .02f;
    float tp = g_rf(c + 0x4F0), ty = g_rf(c + 0x4F4);
    float vp = who == c ? wrap(tp - tp0) / dt : 0, vy = who == c ? wrap(ty - ty0) / dt : 0;
    if (fabsf(vp) > 6) vp = 0;
    if (fabsf(vy) > 6) vy = 0;
    static float idle, fired = 9; const bool steady = state == 0 || state == 3 || state == 7;       /* flying, braking, diving steeper than 35 degrees */
    { HostPad h; lair_host_pad_peek(&h); fired = h.held & H_X ? 0 : fired + dt; }
    idle = who != c || on_p || !steady ? 0 : idle + dt;
    if (who == c && steady) {
        const float coast = 2 / SM;
        if (held_y && !on_y) { ty = wrap(yaw + ry * coast); vy = 0; g_wf(c + 0x4F4, ty); }
        if (held_p && !on_p) { tp = pitch - fabsf(roll) * BANK_PITCH + rp * coast; vp = 0; g_wf(c + 0x4F0, tp); }
        /* Level flight again after a moment without a push: sooner and quicker out of a dive than out of a climb, later when it
         * is nearly level, slower the closer it is, and not while the player aims at something with fire. */
        const bool dive = tp > 0; const float near_ = 1 - (fabsf(tp) < .35f ? fabsf(tp) / .35f : 1);
        const float wait = (dive ? TUNE("lvwaitd", .3f) : TUNE("lvwait", .5f)) + TUNE("lvnear", .7f) * near_;
        if (lair_set[S_AUTO_LEVEL] && !lair_camera_steers() && idle > wait && fired > TUNE("lvfire", 1)) {
            float ease = (idle - wait) / (dive ? TUNE("lveased", .6f) : TUNE("lvease", 1)); ease = ease < 1 ? ease * ease * (3 - 2 * ease) : 1;
            const float step = limit(-tp * (dive ? 2.0f : 1.6f), (dive ? TUNE("lvrated", .8f) : TUNE("lvrate", .5f)) * ease); tp += step * dt; vp = step; g_wf(c + 0x4F0, tp);
        }
    }
    /* Out of the half turn the dragon would hang almost still in the air, too slow to steer: it picks up most of the speed it
     * had, unless the player brakes. The body's velocity: +90 of the rigid body. */
    static float cruise, again;
    if (who != c || state == 6) cruise = again = 0;
    else if (state == 0x14) again = 1.5f;
    else if (again > 0) {
        HostPad h; lair_host_pad_peek(&h); again = h.lt > .1f || state == 3 ? 0 : again - dt;
        float ahead = 0, v[3]; for (int i = 0; i < 3; i++) { v[i] = g_rf(body + 0x90 + 4 * i); ahead += v[i] * fwd[i]; }
        const float goal = fminf(cruise, 140) * TUNE("aboutkeep", .85f), more = fminf(goal - ahead, TUNE("aboutpush", 170) * dt);
        if (steady && ahead < goal && again > 0) for (int i = 0; i < 3; i++) g_wf(body + 0x90 + 4 * i, v[i] + fwd[i] * more);
        if (ahead >= goal) again = 0;
    }
    else if (steady) cruise = g_rf(c + 0xE0);
    held_p = on_p; held_y = on_y; tp0 = tp; ty0 = ty;

    /* (vp / SM: how far the body has to trail a moving target. Counted as an error it would make the turn too fast.) */
    const float ep = wrap(tp + fabsf(roll) * BANK_PITCH - pitch), ey = wrap(ty - yaw), er = wrap(g_rf(c + 0x4F8) - roll);
    float np = limit(vp + K * (ep - vp / SM), TUNE("pmax", 2.8f));
    float ny = limit(vy + K * (ey - vy / SM), TUNE("ymax", 4.0f));
    np = rp + (np - rp) * S; ny = ry + (ny - ry) * S;
    /* The roll is a critically damped spring as well: it eases into the bank and out of it. Solved exactly, so that it is the
     * same at every frame rate; its speed goes on from the last frame's end unless a collision changed the roll. */
    static float rv, rset; const float kr = TUNE("rollk", 9), r0 = who == c && fabsf(rr - rset) < .5f ? rv : rr;
    const float rq = r0 - kr * er, rf = expf(-kr * dt), nr = limit(((rq * dt - er) * rf + er) / dt, 7);
    rv = (r0 - kr * rq * dt) * rf; rset = nr;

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
