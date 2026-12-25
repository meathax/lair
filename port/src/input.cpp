/* The game's controls on a standard two-stick controller.
 *
 * Lair was built around tilting the SIXAXIS. It also holds a complete two-stick scheme, used for a pad without a motion
 * sensor: left stick flies, right stick looks around. The port always reports such a pad, so nothing in the game asks
 * for motion.
 *
 * The moves that only existed as gestures (dash, side strike, half turn...) are put on buttons here. Every control context
 * of the game has a list of named actions ("FlapWings", "Dash") with the buttons bound to them, evaluated once per frame
 * by func_0032F570. After each evaluation this file sets the actions it has its own rule for. */
#include "lair.h"
#include "settings.h"
#include "host_input.h"
#include "ui.h"
#include "camera.h"
#include "tune.h"
#include "lockon.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void func_004627C0_lifted(ppu_context* ctx);       /* replaced outright; the name tells tools/hooks.py */
void func_004627E4_lifted(ppu_context* ctx);
void func_0032F570_lifted(ppu_context* ctx);
void func_00355C70_lifted(ppu_context* ctx);

static volatile LONG64 s_last_play = -10000;
bool lair_in_play(void) { return (LONG64)GetTickCount64() - s_last_play < 250; }

/* The main menu animates a dragon with the same 119 actions as a mission.
 * GAMEstateLair +E2 is the __MainMenu__ flag (0002597C), +DC is set on
 * victory or defeat (00024F44 / 00024D9C) and cleared on restart (000277D8). */
static uint32_t active_mission()
{
    const uint32_t owner = g_r32(0xB52F8C - 0x7FD0), manager = owner ? g_r32(owner) : 0;
    const uint32_t game = manager ? g_r32(manager + 0x50) : 0;
    if (!game || g_r32(game) != 0x100E03A8 || vm_base[game + 0xE2] || vm_base[game + 0xDC]) return 0;
    return game;
}
volatile long lair_ui_open = 0;        /* the PC settings menu is up: the game sees a pad nobody touches */

static volatile LONG s_press; static volatile LONG64 s_press_until;
void lair_press(uint32_t bits, int ms) { InterlockedExchange64(&s_press_until, (LONG64)GetTickCount64() + ms); InterlockedExchange(&s_press, (LONG)bits); }

/* While a page of ours is up, and after it closes until the player has let go of everything, the game sees no input. */
static bool away(const HostPad& h) { return lair_ui_open || h.menu_input; }

/* --- the pad ------------------------------------------------------------------------------------------------------ */

/* func_004627C0(port): has this pad a motion sensor? */
void func_004627C0(ppu_context* ctx) { ctx->gpr[3] = 0; }

/* func_004627E4(port, out): read a pad. Runs on the game's timer thread, about 100 times a second.
 * out: +0 buttons, +8 LX LY RX RY, +18 twelve pressures. The game's own version reads the runtime's (idle) pad, which
 * keeps the connection flags and the resting sensor values as the game expects them. */
void func_004627E4(ppu_context* ctx)
{
    static uint8_t clean[4][0x70]; static uint8_t have[4];
    const uint32_t port = (uint32_t)ctx->gpr[3], out = (uint32_t)ctx->gpr[4];
    if (port < 4 && have[port]) memcpy(vm_base + out, clean[port], 0x48);        /* it leaves old values when nothing is new */
    func_004627E4_lifted(ctx);
    if (port >= 4) return;
    memcpy(clean[port], vm_base + out, 0x70); have[port] = 1;
    if (port) return;

    const bool own = lair_camera_free(); HostPad h; if (own) { lair_host_pad_peek(&h); h.mx = h.my = 0; } else lair_host_pad(&h);
    static LARGE_INTEGER last, f; LARGE_INTEGER q; QueryPerformanceCounter(&q); if (!f.QuadPart) { QueryPerformanceFrequency(&f); last = q; }
    float dt = (float)((double)(q.QuadPart - last.QuadPart) / (double)f.QuadPart); last = q; if (dt < .002f) dt = .002f;
    static uint8_t seen[H_BITS];
    if (s_press) {
        memcpy(seen, h.presses, sizeof seen);
        if ((LONG64)GetTickCount64() < s_press_until) g_w32(out, g_r32(out) | (uint32_t)s_press);
        else InterlockedExchange(&s_press, 0);
        return;
    }
    if (away(h)) { memcpy(seen, h.presses, sizeof seen); return; }

    static const struct { uint32_t h, g; int press; } map[] = {
        { H_LEFT, 1, 0 }, { H_RIGHT, 2, 1 }, { H_DOWN, 4, 3 }, { H_UP, 8, 2 }, { H_L3, 0x10, -1 }, { H_R3, 0x20, -1 },
        { H_LB, 0x40, 8 }, { H_LT, 0x80, -1 }, { H_RB, 0x100, 9 }, { H_RT, 0x200, -1 }, { H_Y, 0x400, 4 }, { H_B, 0x800, 5 },
        { H_A, 0x1000, 6 }, { H_X, 0x2000, 7 }, { H_VIEW, 0x4000, -1 }, { H_MENU, 0x8000, -1 } };
    uint32_t held = h.held;
    for (int i = 0; i < H_BITS; i++) if (h.presses[i] != seen[i]) { held |= 1u << i; seen[i] = h.presses[i]; }
    if ((held & (H_L3 | H_R3)) == (H_L3 | H_R3)) held &= ~(H_L3 | H_R3);          /* both sticks: PC settings, not the game's */
    uint32_t b = g_r32(out);
    for (const auto& e : map) if (held & e.h) { b |= e.g; if (e.press >= 0) g_wf(out + 0x18 + 4 * e.press, 1.0f); }
    if (h.lt > 0) g_wf(out + 0x40, h.lt);
    if (h.rt > 0) g_wf(out + 0x44, h.rt);

    if (own) h.rx = h.ry = 0;                            /* our own camera reads the stick itself */
    /* The mouse turns the camera like a stick whose push is the mouse's speed. */
    const float m = lair_set[S_MOUSE_SPEED] / 100.0f * 0.0011f / dt; static float sx, sy;
    sx += (h.mx * m - sx) * 0.5f; sy += (h.my * m - sy) * 0.5f;
    if (fabsf(sx) > .02f || fabsf(sy) > .02f) { h.rx += sx; h.ry += sy; }
    const float inv = lair_set[S_INVERT_LOOK] ? -1.0f : 1.0f;
    const float v[4] = { h.lx, h.ly, h.rx, h.ry * inv };
    for (int i = 0; i < 4; i++) {
        float x = v[i]; if (x == 0) continue;
        x = x < -1 ? -1 : x > 1 ? 1 : x;
        g_wf(out + 8 + 4 * i, x);
        static const uint32_t neg[4] = { 0x10000, 0x80000, 0x100000, 0x800000 }, pos[4] = { 0x20000, 0x40000, 0x200000, 0x400000 };
        b &= ~(neg[i] | pos[i]); if (x < -.5f) b |= neg[i]; else if (x > .5f) b |= pos[i];
    }
    g_w32(out, b);
}

/* cellPadSetActDirect(port, {small, large}) */
static void set_act_direct(ppu_context* ctx)
{
    const uint32_t p = (uint32_t)ctx->gpr[4];
    if ((uint32_t)ctx->gpr[3] == 0 && p) lair_host_rumble(vm_base[p] != 0, vm_base[p + 1]);
    ctx->gpr[3] = 0;
}
extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
void lair_input_hle(void) { ps3_hle_register_ctx(0xF65544EEu, "cellPadSetActDirect", set_act_direct); }

/* --- the actions ----------------------------------------------------------------------------------------------------- */

/* Moves made of more than one button, in the same mask as H_*. */
enum : uint32_t { V_DASH = 1u << 20, V_DODGE_L = 1u << 21, V_DODGE_R = 1u << 22, V_TURN = 1u << 23, V_LAND = 1u << 24, V_SHAKE = 1u << 25,
                V_LEFT = 1u << 26, V_RIGHT = 1u << 27, V_UPDOWN = 1u << 28 };

struct Rule { const char* name; uint32_t mask; int kind; };      /* kind 0: pressed while any of mask is held; 1: left trigger */
static const Rule k_rules[] = {
    /* in flight */
    { "FlapWings",             H_A | H_RT },
    { "Brake",                 H_LT, 1 },
    { "LockTarget",            H_LB },
    { "PickUp",                H_LB },
    { "Dash",                  V_DASH },
    { "Turn180",               V_TURN },
    { "MarsAttack",            V_SHAKE },                 /* "shake the controller": taps of Circle or the left stick thrown from side to side */
    { "WaspStingAttack",       V_SHAKE },                 /* the same shake, held by the giant wasp */
    { "DodgeLeft",             V_DODGE_L },
    { "DodgeRight",            V_DODGE_R },
    { "DodgeLeft_LockedOn",    V_DODGE_L },
    { "DodgeRight_LockedOn",   V_DODGE_R },
    { "Hover",                 V_LAND },
    { "Land",                  V_LAND },
    /* The dragon on the ground keeps the game's own buttons; only what was done by moving the controller gets some: the
     * lunge R1 (camera behind the dragon stays on L1, the other of its two), the tail spins the D-pad, the half turn L3. */
    { "cameraGetBehind",       H_LB },
    { "lungeSensor",           V_DASH },
    { "spinLeftAttack",        V_DODGE_L },
    { "spinRightAttack",       V_DODGE_R },
    { "turn180sensor",         V_TURN },
    /* the moments when the game asks for a movement of the controller: the left stick or the D-pad the same way */
    { "LeftGesture",           V_LEFT },
    { "RightGesture",          V_RIGHT },
    { "LeftRightGesture",      V_LEFT | V_RIGHT },
    { "UpDownGesture",         V_UPDOWN },
};

struct Context { uint32_t obj; uint8_t seen[H_BITS]; uint32_t move; uint64_t used, flap, thrown, late[3]; float side; };

static Context* context(uint32_t obj, const HostPad& h)
{
    static Context s[24]; Context* oldest = &s[0];
    for (auto& c : s) { if (c.obj == obj) return &c; if (c.used < oldest->used) oldest = &c; }
    *oldest = {}; oldest->obj = obj; memcpy(oldest->seen, h.presses, sizeof h.presses);
    return oldest;
}

static const char* node_name(uint32_t node) { return (const char*)vm_base + node + 4; }

#ifdef LAIR_DEV
/* Every action list the game builds, once: which actions exist where, and what the game binds to them. */
static void log_bindings(uint32_t obj, uint32_t nodes, uint32_t count)
{
    static uint64_t known[64]; static int n_known;
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t i = 0; i < count; i++) for (int k = 0; k < 0x24; k++) hash = (hash ^ vm_base[nodes + i * 0x50 + k]) * 1099511628211ull;
    for (int i = 0; i < n_known; i++) if (known[i] == hash) return;
    if (n_known == 64) return;
    known[n_known++] = hash;
    FILE* f = fopen("binds.log", "a"); if (!f) return;
    fprintf(f, "== object %08X, %u nodes\n", obj, count);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t n = nodes + i * 0x50, spec = g_r32(n + 0x24);
        fprintf(f, "%u\t%u\t%.32s\t%X\t%X\t", i, g_r32(n), node_name(n), spec ? g_r32(spec + 4) : 0, spec ? g_r32(spec + 8) : 0);
        for (int k = 0; k < 8; k++) { const int c = (int)g_r32(n + 0x30 + 4 * k); if (c < 0) break; fprintf(f, "%d ", c); }
        fprintf(f, "\n");
    }
    fclose(f);
}
#endif

#ifdef LAIR_DEV
void func_00024F44(ppu_context* ctx);
#endif
/* func_0032F570(bindings, dt): evaluate one context's actions. bindings: +10 frames during which new presses are ignored
 * (a button held across a change of context), +14 nodes, +18 count. Node, 0x50 bytes: +0 kind (1 button, 2 stick,
 * 3 pressure, 6 gesture), +4 name, +28 state, +29 new press (+28 value, +2C state, +2D new press for a pressure),
 * +30 further nodes that also trigger it. */
void func_0032F570(ppu_context* ctx)
{
    const uint32_t obj = (uint32_t)ctx->gpr[3], nodes = g_r32(obj + 0x14), count = g_r32(obj + 0x18), blocked = g_r32(obj + 0x10);
    struct Hit { uint32_t node; const Rule* rule; uint8_t was; } hit[64]; int hits = 0;
    if (nodes && count < 400)
        for (uint32_t i = 0; i < count && hits < 64; i++) {
            const uint32_t n = nodes + i * 0x50; const char* name = node_name(n);
            for (const auto& r : k_rules)
                if (r.name[0] == name[0] && !strncmp(r.name, name, 32)) { hit[hits++] = { n, &r, vm_base[n + (g_r32(n) == 3 ? 0x2C : 0x28)] }; break; }
        }
#ifdef LAIR_DEV
    if (nodes && count && count < 400) log_bindings(obj, nodes, count);
#endif
    func_0032F570_lifted(ctx);
    const uint32_t game = active_mission();
    const ULONGLONG t = GetTickCount64();
    if (game) InterlockedExchange64(&s_last_play, (LONG64)t);
#ifdef LAIR_DEV
    /* "win 1" (then 2, 3...) in tune.txt: the mission is won, by the game's own function, once the player has been in control for five seconds. */
    static int won = 0; static ULONGLONG since, last; static uint32_t mission;
    if (!game || blocked || lair_ui_open) mission = 0;
    else if (count == 119 || count == 39 || count == 16) {
        if (game != mission || t - last > 300) since = t;
        mission = game; last = t;
        const int win = (int)TUNE("win", 0);
        if (win > won && t - since > (ULONGLONG)TUNE("winwait", 5000)) {
            GuestCall h(ctx); h.gpr[1] -= 0x800; h.gpr[3] = game; func_00024F44(&h);
            if (vm_base[game + 0xDC]) {
                fprintf(stderr, "[win] game %08X level %.64s\n", game, (const char*)vm_base + game + 0x97);
                won = win; mission = 0;
            }
        }
    }
#endif
    if (!hits) return;

    HostPad h; lair_host_pad_peek(&h);
    Context* c = context(obj, h); c->used = GetTickCount64();
    uint32_t held = h.held, went = 0;
    for (int i = 0; i < H_BITS; i++) if (c->seen[i] != h.presses[i]) { c->seen[i] = h.presses[i]; held |= 1u << i; went |= 1u << i; }
    const bool muted = away(h);
    if (muted) {
        held = went = 0; h.lx = h.ly = h.lt = h.rt = 0;
        c->side = 0; c->move = 0; memset(c->late, 0, sizeof c->late);
    }

    /* R1: dash; with the stick held to a side, dodge that way (in flight only). */
    bool ground = false; for (int i = 0; i < hits; i++) if (!strcmp(hit[i].rule->name, "lungeSensor")) ground = true;
    if (went & H_RB) c->move = !ground && fabsf(h.lx) > .6f && fabsf(h.ly) < fabsf(h.lx) ? (h.lx < 0 ? V_DODGE_L : V_DODGE_R) : V_DASH;
    if (held & H_RB) held |= c->move;
    if (went & H_B) held |= V_SHAKE;
    if (fabsf(h.lx) > .6f || fabsf(h.ly) > .6f) {
        const float side = fabsf(h.lx) > fabsf(h.ly) ? (h.lx < 0 ? -1.0f : 1.0f) : (h.ly < 0 ? -2.0f : 2.0f);
        if (side == -c->side && c->used - c->thrown < 350) held |= V_SHAKE;
        if (side != c->side) { c->side = side; } c->thrown = c->used;
    }
    if (h.lx < -.6f || (held & H_LEFT)) held |= V_LEFT;
    if (h.lx > .6f || (held & H_RIGHT)) held |= V_RIGHT;
    if (fabsf(h.ly) > .6f || (held & (H_UP | H_DOWN))) held |= V_UPDOWN;
    if (held & H_LEFT) held |= V_DODGE_L;
    if (held & H_RIGHT) held |= V_DODGE_R;
    if ((held & (H_L3 | H_R3)) == H_L3) held |= V_TURN;
    if ((held & (H_LT | H_RT)) == (H_LT | H_RT)) { held |= V_LAND; held &= ~(uint32_t)H_RT; }      /* both triggers: hover, land, take off */
    const uint32_t flight = !muted && !ground && lair_set[S_CONTROLS] ? lair_flight_controller() : 0;
    const bool original = !lair_set[S_CONTROLS];                          /* as on PS3: both triggers brake, Cross alone flaps, a press a beat */
    if (original) { if (h.rt > h.lt) h.lt = h.rt; held &= ~(uint32_t)H_RT; }

    for (int i = 0; i < hits; i++) {
        const uint32_t n = hit[i].node; const Rule& r = *hit[i].rule; const uint32_t kind = g_r32(n);
        for (int k = 0; k < 8; k++) {                                     /* the game's own buttons for it no longer count */
            const uint32_t child = g_r32(n + 0x30 + 4 * k); if (child >= count) break;
            const uint32_t m = nodes + child * 0x50; g_w32(m + 0x28, 0); if (g_r32(m) == 3) g_w32(m + 0x2C, 0);
        }
        uint8_t on = r.kind == 1 ? h.lt > .1f : (held & r.mask) != 0, edge = 0;
        if (!muted && r.name[0] == 'L' && !strcmp(r.name, "LockTarget")) on = lair_lock_button(ctx, on, (went & r.mask) != 0);
        if (on && !hit[i].was) { if (blocked) on = 0; else edge = 1; }
        if (r.mask == (H_A | H_RT) && r.name[0] == 'F' && !original) {                 /* one press is one beat of the wings: held, they go on beating */
            if (edge) c->flap = c->used; else if (on && c->used - c->flap > (uint64_t)TUNE("flapevery", 480)) on = 0;
        }
        /* Dash, dodge, half turn: a press that comes a moment too early (another move is still ending) is not lost. */
        if (flight && (r.mask == V_DASH || r.mask == V_TURN || r.mask == V_DODGE_L || r.mask == V_DODGE_R)) {
            const uint32_t state = g_r32(flight + 0x574); uint64_t& late = c->late[r.mask == V_DASH ? 0 : r.mask == V_TURN ? 1 : 2]; static uint32_t late_mask;
            if (edge) { late = lair_ms(); late_mask = r.mask; }
            else if (late && r.mask == late_mask) {
                if (lair_ms() - late > (uint64_t)TUNE("late", 300) || state == 0xA || state == 0x12 || state == 0x13 || state == 0x14) late = 0;
                else { on = 1; edge = 1; }
            }
        }
        const float own_brake = r.kind == 1 && flight && !original ? lair_camera_brake() : 0; if (own_brake > .05f) on = 1;
        if (kind == 3) { g_wf(n + 0x28, on ? (r.kind == 1 ? (own_brake > h.lt ? own_brake : h.lt) : 1.0f) : 0.0f); vm_base[n + 0x2C] = on; vm_base[n + 0x2D] = edge; }
        else { vm_base[n + 0x28] = on; vm_base[n + 0x29] = edge; }
    }
}

/* func_00355C70(flight input, dt, read): the player's flight actions, once per frame. The input object is part of the
 * flight controller, 0x150 bytes in. */
void func_00355C70(ppu_context* ctx)
{
    const uint32_t in = (uint32_t)ctx->gpr[3], ctl = in - 0x150, pad = g_r32(g_r32(in + 4) + 0xC);
    func_00355C70_lifted(ctx);
    if (pad) return;
    /* The game's own levelling out (beyond these angles of climb and dive, abruptly) is left to flight.cpp. */
    static uint32_t who; static float lo, hi; const float l = g_rf(ctl + 0x52C), u = g_rf(ctl + 0x530);
    if (who != ctl || l != -90 || u != 90) { who = ctl; lo = l; hi = u; }
    const bool own = lair_set[S_CONTROLS] != 0; g_wf(ctl + 0x52C, own ? -90 : lo); g_wf(ctl + 0x530, own ? 90 : hi);
    float turn = g_rf(in + 0x2D4), pitch = g_rf(in + 0x2C8); if (lair_set[S_INVERT_FLY]) pitch = -pitch;
    lair_camera_steer(&turn, &pitch); g_wf(in + 0x2D4, turn); g_wf(in + 0x2C8, pitch);
}
