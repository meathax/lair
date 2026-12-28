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
#include "flight_motion.h"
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

/* The guest's second ground probe begins at flight height, so it can
 * miss the lip of a deck. Repeat its under-body test (0017F810..87C)
 * ahead along the velocity, from ten units up. Only accept objects the
 * game itself flags as solid footing (0019B52C..570), never a high roof. */
static float deck_clearance(const ppu_context* ctx, uint32_t c, uint32_t skip, V3 pos, V3 velocity, float time)
{
    GuestCall h(ctx);
    const uint32_t m = (uint32_t)((h.gpr[1] - 0x180) & ~0xFull);
    g_wf(m, pos.x + velocity.x * time); g_wf(m + 4, pos.y + 10);
    g_wf(m + 8, pos.z + velocity.z * time); g_wf(m + 12, 0);
    g_w32(m + 0x18, 0);
    h.gpr[1] = m - 0x100;
    h.gpr[3] = c; h.gpr[4] = m; h.gpr[5] = m + 0x10; h.gpr[6] = skip;
    h.gpr[7] = m + 0x20; h.gpr[8] = 0; h.gpr[9] = m + 0x18;
    func_0019B2E8(&h);
    if (!(uint32_t)h.gpr[3] || !vm_base[m + 0x18]) return 1e6f;
    const float gap = pos.y - g_rf(m + 0x10);
    return gap > -5 ? gap : 1e6f;
}

/* Use the very same animated sockets as NODEvis_WingtipVortices
 * (001E31F4..3224). Missing locators are common. Don't assume a particular
 * model, span or even that both wings are spread. */
static void wingtips(const ppu_context* ctx, uint32_t c, V3 pos, V3 axis, V3 tip[2])
{
    const uint32_t vis = g_part(g_r32(c + 0x10), 0xF47AA450);
    const uint32_t tips = g_part(vis, 0xC410875B);
    const uint32_t inst = tips ? g_r32(tips + 0x34) : 0;
    const uint32_t pose = inst ? g_r32(inst + 0xDC) : 0;
    if (!pose) return;
    const uint32_t size = g_r32(tips + 0x78);
    for (uint32_t i = 0; i < size && i < 8; ++i) {
        const uint32_t index = g_r32(tips + 0x38 + i * 8);
        if (index == 0xFFFFFFFF) continue;
        GuestCall h(ctx);
        const uint32_t m = (uint32_t)((h.gpr[1] - 0x180) & ~0xFull);
        memset(vm_base + m, 0, 0x30);
        g_wf(m, 1); g_wf(m + 0x14, 1); g_wf(m + 0x28, 1);
        h.gpr[1] = m - 0x100;
        h.gpr[3] = inst; h.gpr[4] = m; h.gpr[5] = pose; h.gpr[6] = index; h.gpr[7] = 0;
        func_004BC3E8(&h);
        const V3 offset = V3{ g_rf(m + 12), g_rf(m + 28), g_rf(m + 44) } - pos;
        const float span = dot(offset, axis);
        V3& outer = tip[span > 0];
        if (len(offset) < 60 && fabsf(span) > fmaxf(4, fabsf(dot(outer, axis)))) outer = offset;
    }
}

/* A wing brushes obstacles without bringing the entire dragon to a stop.
 * Sweep along each wing for overhangs and along its path for an approaching
 * edge. The motion of the animated socket relative to the body matters in
 * a bank. Limit extrapolation to a fraction of a wing beat. */
struct Wings {
    V3 last[2];
    float bank;
};
static void wings(const ppu_context* ctx, uint32_t c, uint32_t skip, V3 pos, V3& velocity,
                  float dt, float& pitch, float& yaw, Wings& state)
{
    const uint32_t geo = g_r32(c + 0x80);
    const V3 axis = { g_rf(geo), g_rf(geo + 4), g_rf(geo + 8) };
    V3 tip[2] = {};
    wingtips(ctx, c, pos, axis, tip);
    const float fast = ramp((len(velocity) - 65) / 100);
    const V3 travel = velocity * fmaxf(.20f + .14f * fast, dt);
    float turn = 0, lift = 0, bank = 0, pressure = 0, guide = 0;
    for (int i = 0; i < 2; i++) {
        const V3 arm = tip[i], last = state.last[i];
        state.last[i] = arm;
        const float span = len(arm);
        if (span < 4) continue;
        const float side = i ? 1.f : -1.f;
        const V3 delta = arm - last;
        const V3 flap = len(last) > 4 && len(delta) < dt * 180 ? delta * (.065f / dt) : V3{};
        float weight = 0;
        bool ahead = false;
        V3 normal = {};
        auto probe = [&](V3 from, V3 path, float radius, bool across) {
            const float size = len(path);
            if (size < .1f) return;
            const V3 dir = path * (1 / size);
            auto sweep = [&](uint32_t filter) {
                V3 n = {};
                const float distance = lair_sweep(ctx, c, from, dir, size, radius, &n, filter);
                if (distance >= size || dot(dir, n) >= -.02f) return;
                /* A wing still overlapping a wall mustn't tug us back on exit. */
                if (across && dot(velocity, n) > 3) return;
                const float w = across ? ramp((size - distance) / 4) : ramp(1 - distance / size);
                if (w > weight) { weight = w; normal = n; ahead = !across; }
            };
            sweep(skip);
            if (weight < 1) sweep(0);
        };
        probe(pos, arm, .8f, true);
        probe(pos + arm * .58f, travel + flap * .58f, 1.8f, false);
        probe(pos + arm, travel + flap, 1.1f, false);
#ifdef LAIR_DEV
        if (TUNE("wlog", 0) && (weight || TUNE("wlog", 0) > 1))
            printf("[wing] side %.0f span %.1f offset %.1f %.1f %.1f w %.3f n %.2f %.2f %.2f\n",
                   side, dot(arm, axis), arm.x, arm.y, arm.z, weight, normal.x, normal.y, normal.z);
#endif
        if (!weight) continue;
        /* Raise the low wing over a ledge. At a vertical face steer away
         * from the exposed side. Opposing sides cancel in a narrow gap. */
        const float vertical = ramp(fabsf(normal.y) / .7f);
        const float away = cosf(yaw) * normal.x - sinf(yaw) * normal.z;
        const float face = ramp((fabsf(away) - .06f) / .24f);
        const float steer = (copysignf(face, away) - side * (1 - face)) * (1 - vertical) * weight;
        turn += steer;
        if (ahead) guide += steer;
        const float up = normal.y < 0 ? -vertical : vertical;
        lift += up * weight;
        bank += side * up * weight;
        pressure = fmaxf(pressure, weight);
    }
    state.bank += (limit(bank, 1) - state.bank) * (1 - expf(-dt / (pressure > 0 ? .07f : .22f)));
    yaw = wrap(yaw + limit(turn, 1) * .72f * dt);
    pitch -= limit(lift, 1) * .48f * dt;
    /* At full speed the body can travel a whole wingspan before it
     * follows the nose. Bend the horizontal path a few degrees as well.
     * This precedes the body tests, so the new path has to be clear. */
    const float bend = limit(guide, 1) * fast * .64f * dt;
    if (bend) {
        const float cs = cosf(bend), sn = sinf(bend);
        velocity = { velocity.x * cs + velocity.z * sn, velocity.y, velocity.z * cs - velocity.x * sn };
    }
    if (pressure > 0) lair_camera_approach(.45f * pressure);
}

/* Check the path of the body, including sideways drift after a turn. Leave
 * special moves and scripted contacts to the game. */
static void approach(const ppu_context* ctx, uint32_t c, uint32_t body, float dt, float& pitch, float& yaw, float& low, Wings& wing)
{
    const uint32_t grip = g_r32(c + 0xCCC);
    if ((grip && grip != 6) || vm_base[c + 0x5A0] || vm_base[c + 0x760] || !TUNE("slide", 1)) { wing = {}; return; }
    const uint32_t geo = g_r32(c + 0x80), v = body + 0x90;
    V3 velocity = { g_rf(v), g_rf(v + 4), g_rf(v + 8) };
    const float speed = len(velocity);
    if (!geo || !(speed > 1 && speed < 500)) { wing = {}; return; }
    const V3 pos = { g_rf(geo + 0x30), g_rf(geo + 0x34), g_rf(geo + 0x38) };
    const V3 from = pos + V3{0, 1, 0};
    const uint32_t skip = lair_flight_filter();
    if (skip && speed > 20 && TUNE("wings", 1)) {
        wings(ctx, c, skip, pos, velocity, dt, pitch, yaw, wing);
        g_wf(v, velocity.x); g_wf(v + 8, velocity.z);
    } else wing = {};
    if (skip && speed > 20 && TUNE("decks", 1)) {
        const float gap = fminf(deck_clearance(ctx, c, skip, pos, velocity, .32f), deck_clearance(ctx, c, skip, pos, velocity, .16f));
        if (gap < low) {
#ifdef LAIR_DEV
            if (TUNE("flog", 0)) printf("[deck] dt %.4f speed %.1f low %.2f gap %.2f vy %.2f\n", dt, speed, low, gap, velocity.y);
#endif
            low = gap;
        }
    }
    const V3 dir = velocity * (1 / speed);
    const float reach = speed * fmaxf(.24f, dt);
    /* A wider sweep at speed suggests a direction on a near miss.
     * Only a contact along the body's own path can brake it. */
    const float radius = TUNE("bodyradius", 4.5f);
    const float outer = radius + TUNE("margin", 6.5f) * ramp((speed - 40) / 120);
    V3 n = {};
    float distance = lair_sweep(ctx, c, from, dir, reach, outer, &n);
    bool graze = false;
    if (distance < reach && outer > radius) {
        V3 inner = {};
        const float hit = lair_sweep(ctx, c, from, dir, reach, radius, &inner);
        if (hit < reach) { distance = hit; n = inner; }
        else graze = true;
    }
    /* A hull or parapet may stop the player while allowing the camera
     * through. Check the inner path with the game's own body filter too. */
    if (skip && TUNE("solid", 1)) {
        V3 solid = {};
        const float hit = lair_sweep(ctx, c, from, dir, reach, radius, &solid, skip);
        if (hit < reach && (graze || hit < distance) && dot(dir, solid) < 0) {
            distance = hit; n = solid; graze = false;
#ifdef LAIR_DEV
            if (TUNE("flog", 0)) printf("[solid] speed %.1f distance %.2f\n", speed, distance);
#endif
        }
    }
    if (distance >= reach) return;
    const float closing = -dot(velocity, n);
    if (!(closing > 0)) return;
    const bool down = n.y < -.25f || (n.y < .25f && g_rf(c + 0x8D4) - from.y < 15);
    float removed = 0;
    if (!graze) {
        const V3 incoming = velocity;
        removed = slide(velocity, n, distance, dt);
        /* Carry momentum around the face, provided the escape route isn't
         * itself blocked by a second wall, a deck or an overhang. */
        const V3 extra = deflect(incoming, n, removed, down);
        if (len(extra) > .01f && TUNE("deflect", 1)) {
            const V3 next = velocity + extra;
            const float speed2 = len(next), travel = speed2 * dt;
            if (speed2 > 1 && speed2 <= speed && travel > .001f) {
                const V3 forward = next * (1 / speed2);
                auto clear = [&](uint32_t filter) {
                    V3 wall = {};
                    const float gap = lair_sweep(ctx, c, from, forward, travel, radius, &wall, filter);
                    return gap >= travel || dot(wall, forward) >= 0;
                };
                if (clear(0) && (!skip || clear(skip))) {
                    velocity = next;
#ifdef LAIR_DEV
                    if (TUNE("flog", 0)) printf("[carry] speed %.2f removed %.2f tangent %.2f final %.2f\n", speed, removed, len(extra), speed2);
#endif
                }
            }
        }
        g_wf(v, velocity.x); g_wf(v + 4, velocity.y); g_wf(v + 8, velocity.z);
    }
    /* Skim a wall on the side already being travelled. Climb on a square
     * approach or duck under a ceiling. Ease off as the nose turns clear. */
    const float sy = sinf(yaw), cy = cosf(yaw), cp = cosf(pitch);
    const float into = -dot({ sy * cp, -sinf(pitch), cy * cp }, n);
    const float side = cy * n.x - sy * n.z;
    const float weight = ramp(1 - distance / reach) * ramp(into / .45f) * (graze ? .35f * ramp(closing / 30) : 1);
    lair_camera_approach(weight * ramp(closing / 45));
    const float bank = ramp((fabsf(side) - .12f) / .42f) * (1 - ramp(fabsf(n.y) / .7f));
    yaw = wrap(yaw + copysignf(bank * 1.8f * weight * dt, side));
    const float lift = (1 - bank) * 1.6f * weight * dt;
    if (down && pitch < .65f) pitch += lift;
    if (!down && pitch > -.85f) pitch -= lift;
#ifdef LAIR_DEV
    if (TUNE("flog", 0)) printf("[%s] dt %.4f speed %.2f dist %.3f n %.3f %.3f %.3f closing %.2f removed %.2f lift %.4f side %.3f\n",
        graze ? "near" : "slide", dt, speed, distance, n.x, n.y, n.z, closing, removed, lift, side);
#endif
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
    if (now - last > 600) who = 0;               /* the game skips this during scenes, pursuits and the air fight: heights and angles from before are no measure */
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
    /* Scenery and the edge of the level can set a new heading and full
     * bank in a single tick. Keep the game's destination but don't treat
     * that step as a request for maximum angular velocity. Yield immediately
     * to a deliberate turn, a special move, or scripted control. */
    static float deflection;
    static bool was_steady;
    const uint32_t grip = g_r32(c + 0xCCC);
    const bool ordinary = steady && (!grip || grip == 6) && !vm_base[c + 0x5A0] && !vm_base[c + 0x760];
    if (who != c || !ordinary || on_y || !was_steady) deflection = 0;
    else if (fabsf(wrap(ty - ty0)) > fmaxf(.20f, dt * 3.5f)) {
        deflection = 1; vy = 0;
        lair_camera_approach(1);
#ifdef LAIR_DEV
        if (TUNE("flog", 0)) printf("[deflect] dt %.4f heading %.3f step %.3f bank %.3f\n", dt, yaw, wrap(ty - ty0), g_rf(c + 0x4F8));
#endif
    } else deflection *= expf(-dt / .27f);
    was_steady = ordinary;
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
    /* At the border of the level the game turns the dragon back by itself, and for those seconds the stick does nothing: it kept
     * the angle of a dive all the way to the ground. It flies level instead. */
    const bool turned = state == 1;
    if (who == c && turned) { const float step = limit(-tp * 1.8f, .7f); tp += step * dt; vp = step; g_wf(c + 0x4F0, tp); }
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
    /* The ground and the top of the level: the nose comes round in time for the speed. (The game only limits the angle by the
     * height, which is too late for a fast dive.) Not while the player pushes on into a slam, where the game would do one, nor
     * with both triggers held to land. */
    static float y0, sink, ground, rise; static bool rose;
    static Wings wing;
    bool checked = false;
    const uint32_t geo = g_r32(c + 0x80);
    const float y = geo ? g_rf(geo + 0x34) : y0;          /* followed through every move, or the first frame after one would see a fall */
    sink = who == c && geo ? sink + (limit((y0 - y) / dt, 200) - sink) * (1 - expf(-dt * 20)) : 0; y0 = y;
    if (who != c || !geo || !(steady || turned)) { rose = false; rise = 0; }
    if (who == c && geo && (steady || turned) && TUNE("guard", 1)) {
        const float v = g_rf(c + 0xE0) > 30 ? g_rf(c + 0xE0) : 30;
        float low = 1e6f, slope = 0;                         /* the heights the game measured in this frame: here, and 50 units ahead */
        const float g1 = g_rf(c + 0x1150), g2 = g_rf(c + 0x1184);
        /* An overhead deck is not ground at either sample, nor part of a slope. */
        const bool s1 = y - g1 > -5 && fabsf(y - g1 - g_rf(c + 0x1178)) < .1f;
        const bool s2 = y - g2 > -5 && fabsf(y - g2 - g_rf(c + 0x1188)) < .1f;
        if (s1) low = y - g1;
        if (s2 && y - g2 < low) low = y - g2;
        /* Rising ground: seen under the dragon, and ahead as long as it is a hill and not a wall or a bridge. */
        if (s1) { const float up = (g1 - ground) / dt; rise += ((rose && up > 0 && up < v ? up / v : 0) - rise) * (1 - expf(-dt * 10)); ground = g1; } rose = s1;
        if (s1) slope = fminf(rise, .8f); else rise = 0;
        if (s1 && s2 && (g2 - g1) < 35) slope = fmaxf(slope, fminf(atanf((g2 - g1) / 50), .8f));
        const float W = TUNE("pullrate", 1.4f), clear = TUNE("clearance", 10), lead = TUNE("pulllead", .4f), top = g_rf(c + 0x8D4);
        auto most = [&](float room) { const float x = (room < 0 ? 0 : room) * W / v; return x < 1 ? acosf(1 - x) : 1.571f; };
        HostPad h; lair_host_pad_peek(&h); const uint32_t area = g_r32(c + 0x1C);
        const bool slam = lair_stick.dive > .4f && tp > .52f && vm_base[c + 0x568] && !vm_base[c + 0x1180] && area && (g_r32(area + 0x760) & g_r32(c + 0x8E4) & 0x20);
        float want = tp;
        if (!slam && !(h.lt > .1f && h.rt > .1f)) {
            if (steady && !(h.held & (H_B | H_Y))) {
                float steer = ty;
                approach(&in, c, body, dt, want, steer, low, wing);
                checked = true;
                if (steer != ty) { ty = steer; vy = wrap(ty - ty0) / dt; g_wf(c + 0x4F4, ty); }
            }
            const float room = low - clear - (sink > 0 ? sink : 0) * lead;
            /* The circular pull-out limit has an infinite slope at zero
             * clearance. Ease into a skim there so holding dive does not
             * alternate between a steep dive and a hard pull-up. */
            const float skim = fminf(most(room), fmaxf(0, room) / (v * TUNE("skim", .42f)));
            want = fminf(want, fmaxf(skim - slope - (room < 0 ? fminf(-room / (v * .35f), .35f) : 0), -.8f));
#ifdef LAIR_DEV
            if (TUNE("flog", 0) >= 2)
                printf("[ground] dt %.4f speed %.2f h %.2f ahead %.2f sink %.2f slope %.3f wish %.3f limit %.3f\n",
                    dt, v, s1 ? y - g1 : -999.f, s2 ? y - g2 : -999.f, sink, slope, tp, want);
#endif
        }
        if (top < 1e30f) want = fmaxf(want, -most(top - y - clear + (sink < 0 ? sink : 0) * lead));
        if (want != tp) { tp = tp0 + limit(want - tp0, (slope > .1f ? 2.8f : 2.2f) * dt); vp = (tp - tp0) / dt; g_wf(c + 0x4F0, tp); }
    }
    if (!checked) wing = {};
    held_p = on_p; held_y = on_y; tp0 = tp; ty0 = ty;

    /* (vp / SM: how far the body has to trail a moving target. Counted as an error it would make the turn too fast.) */
    const float bank = g_rf(c + 0x4F8), soften = ramp(deflection * 2);
    /* At a corner the guest can alternate between full left and right
     * bank every few ticks. Dampen only that uncommanded reversal. */
    static float guided;
    if (soften > 0) guided += limit(bank - guided, dt * 4);
    else guided = bank;
    const float roll_target = bank + (.45f * guided - bank) * soften;
    const float offset = .30f * wing.bank - bank * .45f * fabsf(wing.bank);
    const float ep = wrap(tp + fabsf(roll) * BANK_PITCH - pitch), ey = wrap(ty - yaw), er = wrap(roll_target + offset - roll);
    float np = limit(vp + K * (ep - vp / SM), TUNE("pmax", 2.8f));
    float ny = limit(vy + K * (ey - vy / SM), TUNE("ymax", 4.0f));
    if (soften > 0) {
        const float rate = limit(ny, 4 - 2.3f * soften);
        const float eased = ry + limit(rate - ry, 11 * dt);
        ny = rate + (eased - rate) * soften;
    }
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
