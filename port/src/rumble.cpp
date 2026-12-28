/* The game's own vibration. The whole system is in the program -- fourteen effects with their lengths and strengths, asked for
 * when the player is hit, dies or can breathe fire again -- but the console's first controller had no motors, so the last step,
 * the one that would reach them, was never made. It is made here: each request becomes a pulse of the controller in use.
 *
 * An effect has a length (ms), a share of the fast motor, and a strength at its start (table at 10133018 and next to it). The
 * object: +4 the player, +8 which one, +C the controller (-1: none, always so), +10 the effect that runs; a stronger one wins.
 *
 * Only the rider on foot has such an object. For the flying dragon the hits are read from its health (lair_flight_hurt). */
#include "lair.h"
#include "settings.h"
#include "camera.h"
#include "host_input.h"
#include <windows.h>
#include <stdio.h>

void func_002DBB6C_lifted(ppu_context* ctx);       /* (object, effect) */
void func_002DBC14_lifted(ppu_context* ctx);       /* (object, a hit): 5, 6 or 7 by how much health it takes */

static bool pulse(int effect, float by)
{
    static ULONGLONG at, until; static int runs = -1; const ULONGLONG t = GetTickCount64();
    static ULONGLONG asked; const bool goes_on = effect == runs && t - asked < 150;        /* asked for in every frame: one pulse */
    if (effect == runs) asked = t;
    if (goes_on || (t < until && (effect < runs || (effect == runs && t < at + (until - at) / 2)))) return false;
    const int ms = (int)g_rf(0x101330C0 + 4 * effect); const float strong = g_rf(0x10133018 + 4 * effect) * by, fast = g_rf(0x10133088 + 4 * effect);
    if (ms <= 0 || ms > 5000) return false;
    at = t; until = t + ms; runs = effect; asked = t;
    if (effect == 2) lair_host_rumble_pulse(0, strong * .5f, ms);                      /* fire is ready again: a light tap */
    else lair_host_rumble_pulse(strong * .85f, strong * fast * .7f, ms);
#ifdef LAIR_DEV
    printf("[rumble] effect %d, %d ms, %.2f\n", effect, ms, strong); fflush(stdout);
#endif
    return true;
}

static void feel(uint32_t object, int effect)
{
#ifdef LAIR_DEV
    printf("[rumble] asked: effect %d, player %d, controller %d, controls %d\n", effect, (int)g_r32(object + 8), (int)g_r32(object + 0xC), lair_set[S_CONTROLS]); fflush(stdout);
#endif
    if (lair_set[S_CONTROLS] && effect >= 0 && effect <= 13 && !g_r32(object + 8)) pulse(effect, 1);
}

void func_002DBB6C(ppu_context* ctx)
{
    const uint32_t object = (uint32_t)ctx->gpr[3]; const int effect = (int32_t)ctx->gpr[4];
    func_002DBB6C_lifted(ctx); if (object) feel(object, effect);
}

void func_002DBC14(ppu_context* ctx)
{
    /* The game works the effect out only for a player with a controller: let it believe so for a moment. */
    const uint32_t object = (uint32_t)ctx->gpr[3], pad = g_r32(object + 0xC), ran = g_r32(object + 0x10);
    if (pad == ~0u) { g_w32(object + 0xC, 0); g_w32(object + 0x10, 0); }
    func_002DBC14_lifted(ctx);
    const int effect = (int32_t)g_r32(object + 0x10);
    if (pad == ~0u) { g_w32(object + 0xC, pad); g_w32(object + 0x10, ran); }
    feel(object, effect);
}

/* A part of the player's object (+24: the list of them) by its type. */
static uint32_t part(uint32_t object, uint32_t type)
{
    const uint32_t list = object + 0x24; uint32_t n = object ? g_r32(list) : 0;
    for (int i = 0; i < 100 && n && n != list; i++, n = g_r32(n)) { const uint32_t p = g_r32(n + 8); if (p && g_r32(p + 0x10) == type) return p; }
    return 0;
}

/* Once per frame of flight. Health: +24 (of 1000), before it +28, a shield (of 100) that grows back. Fire takes a little in every
 * frame, a ball of fire tens at once: the losses are added up and forgotten within a third of a second, the same at any frame rate.
 * The fury (+28, full at the whole number in [+F0]) decides whether the game offers a finishing move: a light tap when it is full. */
void lair_flight_hurt(uint32_t c)
{
    static const uint32_t HEALTH = 0x029D8625, FURY = 0x73CBD55A;
    static uint32_t who, health, fury; static float had, sum; static bool full;
    if (who != c || !health || g_r32(health + 0x10) != HEALTH || (fury && g_r32(fury + 0x10) != FURY)) {
        const uint32_t p = g_r32(c + 0x10); who = c; health = part(p, HEALTH); fury = part(p, FURY);
        had = health ? g_rf(health + 0x24) + g_rf(health + 0x28) : 0; sum = 0; full = true;
    }
    if (health && g_r32(health + 0x10) == HEALTH) {
        const float now = g_rf(health + 0x24) + g_rf(health + 0x28), lost = had - now, dt = g_rf(c + 0x130); had = now;
        sum *= dt > 0 && dt < .33f ? 1 - dt * 3 : dt > 0 ? 0 : 1;
        if (lost > 0 && lost < 5000) {
            sum += lost; const float hard = sum < 60 ? sum / 60 : 1;
            if (sum > .8f && lair_set[S_CONTROLS] && pulse(sum < 10 ? 5 : sum < 40 ? 6 : 7, .4f + .6f * hard)) {
                if (lair_camera_free()) lair_camera_jolt((.003f + .021f * hard) * lair_set[S_SHAKE] / 100);          /* .2 to 1.4 degrees */
#ifdef LAIR_DEV
                printf("[rumble] the dragon lost %.1f, %.1f in this hit\n", lost, sum); fflush(stdout);
#endif
            }
        }
    }
    if (fury && g_r32(fury + 0x10) == FURY) {
        const uint32_t type = g_r32(fury + 0xF0); const float most = type ? (float)(int)g_r32(type) : 0; const bool now = most > 0 && g_rf(fury + 0x28) >= most;
        if (now && !full && lair_set[S_CONTROLS]) pulse(2, 1);
        full = now;
    }
}
