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

/* The main menu also runs videos as backgrounds. Only the full-screen players take a fixed
 * confirm button in addition to the player's own Cross binding. */
static uint32_t mission_film()
{
    const uint32_t manager = g_r32(g_r32(0xB52F8C - 0x7FD0)), video = manager ? g_r32(manager + 0x5C) : 0;
    return video && g_r32(video + 4) == 4 ? video : 0;    /* 0003C2C0: Screen: Video is up */
}

static bool playing_film()
{
    if (mission_film()) return true;
    const uint32_t player = g_r32(g_r32(0xB5B0EC)), stream = player ? g_r32(player + 0x20) : 0;
    if (!stream) return false;
    const char* name = (const char*)vm_base + stream + 0x1D;    /* 006E7A88, 006E88CC */
    static const char* const films[] = { "video/thx_trailer_video", "video/docu_part", "video/e32006trailer_", "video/tgs2005_", "video/chicken_code", "video/hotcoffee" };
    for (const char* film : films) if (!_strnicmp(name, film, strlen(film))) return true;
    return false;
}

/* The two real-time scene players test the pad's pressed bits (+74) after their own timers and replay checks.
 * Open those gates on the press, leaving the actual skip, script callbacks and camera restoration to the game.
 * Interactive finishing moves have a separate player. */
static void scene_input(uint32_t pad, const HostPad& h)
{
    static uint8_t seen, cross;
    static uint32_t pending_mini, pending_video, pending_player;
    /* A mapped press is already on its way through the timer thread. Don't send it twice. */
    const bool confirm = h.ui_presses[U_OK] != seen && h.presses[0] == cross;
    seen = h.ui_presses[U_OK]; cross = h.presses[0];
    const uint32_t pressed = g_r32(pad + 0x74);
    if (away(h) || s_press) { pending_mini = pending_video = 0; return; }
    const bool tap = confirm || (pressed & PS_CROSS);
    if (!tap && !pending_mini && !pending_video) return;

    /* Screen: Video accepts Cross as soon as the decoder opens. Stopping
     * there leaves the stream waiting forever for its first packet. The
     * player sets +23E immediately after cellVdecStartSeq (006E82C4..CC).
     * Keep the edge only for this screen and player, through startup. */
    if (tap || pending_video) {
        const uint32_t video = mission_film(), player = video ? g_r32(g_r32(0xB5B0EC)) : 0;
        const uint32_t phase = player ? g_r32(player + 0x214) : 0;
        const bool queued = pending_video && pending_video == video && pending_player == player;
        pending_video = 0;
        if ((queued || tap) && phase >= 1 && phase <= 3) {
            pending_mini = 0;
            if (!vm_base[player + 0x23E]) {
                pending_video = video; pending_player = player;
                g_w32(pad + 0x74, pressed & ~PS_CROSS);
                return;
            }
            g_w32(pad + 0x74, pressed | PS_CROSS);
            return;
        }
        if (!tap && !pending_mini) return;
    }

    const uint32_t mini = g_r32(0xB51CCC);               /* 003B2954, 002C5014 */
    /* A mini scene spends four ticks setting up its camera. 002C4FBC starts it on the last one.
     * Carry an early tap only as far as that same queued scene. */
    const uint32_t queued = mini && g_r32(mini + 0xA0) ? g_r32(mini + 0xA4) : 0;
    const bool buffered = pending_mini && pending_mini == queued;
    pending_mini = 0;
    if (!buffered && !confirm && !(pressed & PS_CROSS)) return;

    const uint32_t igc = g_r32(g_r32(0xB5A274));         /* 00685BD8, 00686888 */
    if (igc && vm_base[igc] && g_r32(igc + 0x1C)) {
        if (buffered) return;
        g_wf(igc + 0x40, 0);
        vm_base[igc + 0x44] = 1;
    } else if (mini && (vm_base[mini] || queued)) {
        if (queued && g_r32(mini + 0xA0) > 1) { pending_mini = queued; return; }
        g_wf(mini + 0xBC, 0);
        vm_base[mini + 0xC4] = 1;
    } else if (!confirm || !playing_film()) return;
    if (confirm || buffered) g_w32(pad + 0x74, pressed | PS_CROSS);
}

/* func_0045C9C4(pad): once a frame the game takes over (to +70) what its timer thread read last (+0); +E0 is the port. The left
 * stick is read again here: the timer's value is up to 10 ms old, by a different amount each frame. */
static volatile LONG s_taken;
void func_0045C9C4_lifted(ppu_context* ctx);
void func_0045C9C4(ppu_context* ctx)
{
    const uint32_t pad = (uint32_t)ctx->gpr[3];
    func_0045C9C4_lifted(ctx);
    if (g_r32(pad + 0xE0)) return;
    InterlockedIncrement(&s_taken);
    HostPad h; lair_host_pad_peek(&h);
    scene_input(pad, h);
    if (s_press || away(h)) return;
    g_wf(pad + 0x78, h.lx); g_wf(pad + 0x7C, h.ly);
}

/* func_004627E4(port, out): read a pad. Runs on the game's timer thread, about 100 times a second.
 * out: +0 buttons, +8 LX LY RX RY, +18 twelve pressures. The game's own version reads the runtime's (idle) pad, which
 * keeps the connection flags and the resting sensor values as the game expects them. */
void func_004627E4(ppu_context* ctx)
{
    static uint8_t clean[4][0x70]; static uint8_t have[4]; static uint32_t tapped; static LONG taken; static ULONGLONG tapped_at;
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
        memcpy(seen, h.presses, sizeof seen); tapped = 0;
        if ((LONG64)GetTickCount64() < s_press_until) g_w32(out, g_r32(out) | (uint32_t)s_press);
        else InterlockedExchange(&s_press, 0);
        return;
    }
    if (away(h)) { memcpy(seen, h.presses, sizeof seen); tapped = 0; return; }

    static const struct { uint32_t h, g; int press; } map[] = {
        { H_LEFT, 1, 0 }, { H_RIGHT, 2, 1 }, { H_DOWN, 4, 3 }, { H_UP, 8, 2 }, { H_L3, 0x10, -1 }, { H_R3, 0x20, -1 },
        { H_LB, 0x40, 8 }, { H_LT, 0x80, -1 }, { H_RB, 0x100, 9 }, { H_RT, 0x200, -1 }, { H_Y, 0x400, 4 }, { H_B, 0x800, 5 },
        { H_A, 0x1000, 6 }, { H_X, 0x2000, 7 }, { H_VIEW, 0x4000, -1 }, { H_MENU, 0x8000, -1 } };
    /* A tap stays until a frame has taken it over; not for long, or one made while a level loads would come out at its start. */
    if (taken != s_taken || GetTickCount64() - tapped_at > 300) { taken = s_taken; tapped = 0; }
    for (int i = 0; i < H_BITS; i++) if (h.presses[i] != seen[i]) { tapped |= 1u << i; tapped_at = GetTickCount64(); seen[i] = h.presses[i]; }
    uint32_t held = h.held | tapped;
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
    { "MarsAttack",            V_SHAKE },                 /* shake prompts: Circle or the left stick thrown from side to side */
    { "WaspStingAttack",       V_SHAKE },                 /* the same shake, held by the giant wasp */
    /* Flown round a Warbeast on the tether, the game shows its dash prompt and waits for a flap or any jerk of the
     * controller to pull the beast down (0019B0C8): every button that stands for one of those moves will do. */
    { "SensorAnyGesture",      H_RB | V_DASH | V_SHAKE | V_TURN | V_DODGE_L | V_DODGE_R },
    { "DodgeLeft",             V_DODGE_L },
    { "DodgeRight",            V_DODGE_R },
    { "DodgeLeft_LockedOn",    V_DODGE_L },
    { "DodgeRight_LockedOn",   V_DODGE_R },
    { "Hover",                 V_LAND },
    { "Land",                  V_LAND },
    /* The dragon on the ground keeps the game's own buttons; only what was done by moving the controller gets some: the
     * tail slam R1 (camera behind the dragon stays on L1, the other of its two), the tail spins the D-pad, the half turn L3.
     * The game asks for the lunge too but does nothing with the answer; the slam is tailAttackSensor (0031E900). */
    { "cameraGetBehind",       H_LB },
    { "lungeSensor",           V_DASH },
    { "tailAttackSensor",      V_DASH },
    { "spinLeftAttack",        V_DODGE_L },
    { "spinRightAttack",       V_DODGE_R },
    { "turn180sensor",         V_TURN },
    /* the moments when the game asks for a movement of the controller: the left stick or the D-pad the same way */
    { "LeftGesture",           V_LEFT },
    { "RightGesture",          V_RIGHT },
    { "LeftRightGesture",      V_LEFT | V_RIGHT },
    { "UpDownGesture",         V_UPDOWN },
};

struct Context { uint32_t obj; uint8_t seen[H_BITS]; uint32_t move, stale; uint64_t used, clock, flap, thrown; float side;       /* stale: still held from the pause menu; clock: runs while the list is asked, a frame counts for no more than 100 ms */
                 uint32_t pend; bool waiting; uint64_t pend_at, pend_free, cut;       /* the move asked for: during another one, when, since when it could begin, since when the brake is let go for it */
                 uint64_t both, l3, aside_at, shake_at; bool l3_hard; uint32_t aside; };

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
void func_001A9F4C(ppu_context* ctx);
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
        /* "skydive 1" (then 2...): the game's own start of a skydive, which only level scripts ask for (scripts/skydive.py) */
        static int dived = 0; const int dive = (int)TUNE("skydive", 0); const uint32_t flying = count == 119 ? lair_flight_controller() : 0;
        if (dive > dived && flying && !g_r32(flying + 0xE38)) {
            GuestCall h(ctx); h.gpr[1] -= 0x800; h.gpr[3] = flying; func_001A9F4C(&h); dived = dive;
            fprintf(stderr, "[skydive] state %u\n", g_r32(flying + 0xE38));
        }
    }
#endif
    if (!hits) return;

    HostPad h; lair_host_pad_peek(&h);
    Context* c = context(obj, h); const uint64_t before = c->used; c->used = GetTickCount64();
    c->clock += c->used - before < 100 ? c->used - before : 100; const uint64_t clock = c->clock;
    /* The game asks nothing while its pause menu is up: what was pressed there is not for the dragon, nor what is still held from it. */
    const bool resumed = before && c->used - before > 500;
    if (resumed) { memcpy(c->seen, h.presses, sizeof c->seen); c->stale = h.held & (H_A | H_B | H_X | H_Y | H_RB | H_L3 | H_R3 | H_LEFT | H_RIGHT | H_UP | H_DOWN); }
    uint32_t held = h.held, went = 0;
    for (int i = 0; i < H_BITS; i++) if (c->seen[i] != h.presses[i]) { c->seen[i] = h.presses[i]; held |= 1u << i; went |= 1u << i; }
    c->stale &= h.held & ~went; held &= ~c->stale;
    const bool muted = away(h);
    if (muted) held = went = 0, h.lx = h.ly = h.lt = h.rt = 0;
    if (muted || resumed) { c->side = 0; c->move = c->aside = 0; c->pend = 0; c->cut = c->both = c->l3 = 0; }

    /* R1: dash; with the stick held to a side, dodge that way (in flight only). */
    bool ground = false; for (int i = 0; i < hits; i++) if (!strcmp(hit[i].rule->name, "lungeSensor")) ground = true;
    const uint32_t flight = !muted && !ground && lair_set[S_CONTROLS] ? lair_flight_controller() : 0, state = flight ? g_r32(flight + 0x574) : 0;
    if (flight && (fabsf(h.ly) > fabsf(h.lx) || (c->aside && fabsf(h.lx) > .12f && (h.lx < 0) != (c->aside == V_DODGE_L)))) c->aside = 0;
    if (fabsf(h.lx) > .6f && fabsf(h.ly) <= fabsf(h.lx)) { c->aside = h.lx < 0 ? V_DODGE_L : V_DODGE_R; c->aside_at = c->used; }
    if (went & H_RB) c->move = !ground && c->aside && c->used - c->aside_at <= (flight ? 120u : 0u) ? c->aside : V_DASH;          /* a stick already on its way back still counts */
    if (held & H_RB) held |= c->move;
    /* Repeat only the two shake actions. The normal strike, bite, and
     * timed directional gestures still get exactly the player's input. */
    if (!(held & H_B) || blocked || !lair_set[S_CONTROLS]) c->shake_at = 0;
    if (went & H_B) {
        held |= V_SHAKE;
        if (!blocked && lair_set[S_CONTROLS]) c->shake_at = clock + 240;
    } else if (c->shake_at && clock >= c->shake_at) {
        held |= V_SHAKE; c->shake_at = clock + 150;
    }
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
    /* L3 waits a moment for R3, since both are the settings page. In flight with the Enhanced controls it is a tap: squeezed by
     * accident in a hard turn it stays down and does nothing. A key has neither problem. */
    bool turned = false; const bool key = h.kind == HK_KEYBOARD;
    if (went & H_L3) { c->l3 = c->used; c->l3_hard = !key && h.lx * h.lx + h.ly * h.ly > .72f; }
    if (held & H_R3) c->l3 = 0;
    if (c->l3) {
        const uint64_t age = key ? 50 : c->used - c->l3; const bool down = (h.held & H_L3) != 0;
        if (!flight) { if (!down || age >= 50) held |= V_TURN; if (!down) c->l3 = 0; }
        else if (c->l3_hard ? !down && age <= 250 : !down || age >= 50) { turned = true; held |= V_TURN; c->l3 = 0; } else if (age > 250) c->l3 = 0;
    }
    if ((held & (H_LT | H_RT)) == (H_LT | H_RT)) { held |= V_LAND; held &= ~(uint32_t)H_RT; c->both = clock; }      /* both triggers: hover, land, take off */
    else if (c->both) {                                    /* the finger that leaves last neither flaps nor brakes the hover or the landing away */
        if (flight && (state == 6 || state == 0xE) && clock - c->both < 350) { held &= ~(uint32_t)(H_RT | H_LT); h.lt = 0; } else c->both = 0;
    }
    /* Dash, dodge, half turn: a press during another move waits for its end, one that comes a moment too early is not lost, and
     * the brake, during which the game starts none of them, is let go for it.
     * The pursuit and the air fight (15, 16) have moves of their own. */
    const bool busy = (state >= 0xA && state <= 0xD) || state == 0x12 || state == 0x13 || state == 0x14;
    const uint32_t asked = !flight ? 0 : (went & H_RB) ? c->move : (went & H_LEFT) ? V_DODGE_L : (went & H_RIGHT) ? V_DODGE_R : turned ? V_TURN : 0;
    if (asked) { c->pend = asked; c->waiting = busy; c->pend_at = c->pend_free = clock; c->cut = 0; }
    else if (c->pend) {
        if (c->waiting && !busy) { c->waiting = false; c->pend_free = clock; }
        if (!flight || blocked || state == 0xE || state > 0x14 || (c->waiting ? clock - c->pend_at > (uint64_t)TUNE("buf_move", 450) : busy || clock - c->pend_free > (uint64_t)TUNE("late", 300))) c->pend = 0;
    }
    const bool ready = c->pend && !c->waiting && !blocked; if (!ready) c->cut = 0; else if (state == 3 && !c->cut && !(held & V_LAND)) c->cut = clock;
    const bool let_go = c->cut && clock - c->cut <= 150;
    const bool original = !lair_set[S_CONTROLS];                          /* as on PS3: both triggers brake, Cross alone flaps, a press a beat */
    if (original) { if (h.rt > h.lt) h.lt = h.rt; held &= ~(uint32_t)H_RT; }
    if (flight && (went & H_X)) lair_host_rumble_pulse(.25f, .4f, 200);                    /* fire */

    for (int i = 0; i < hits; i++) {
        const uint32_t n = hit[i].node; const Rule& r = *hit[i].rule; const uint32_t kind = g_r32(n);
        for (int k = 0; k < 8; k++) {                                     /* the game's own buttons for it no longer count */
            const uint32_t child = g_r32(n + 0x30 + 4 * k); if (child >= count) break;
            const uint32_t m = nodes + child * 0x50; g_w32(m + 0x28, 0); if (g_r32(m) == 3) g_w32(m + 0x2C, 0);
        }
        uint8_t on = r.kind == 1 ? h.lt > .1f && !let_go : (held & r.mask) != 0, edge = 0;
        if (!original && ground && (held & H_R3) && !strcmp(r.name, "cameraGetBehind")) on = 1;
        if (on && !hit[i].was) { if (blocked) on = 0; else edge = 1; }
        if (r.mask == (H_A | H_RT) && r.name[0] == 'F' && !original) {                 /* one press is one beat of the wings: held, they go on beating */
            if (edge) c->flap = c->used; else if (on && c->used - c->flap > (uint64_t)TUNE("flapevery", 480)) on = 0;
        }
        if (ready && r.mask == c->pend) on = edge = state != 3;
        if (kind == 3) { g_wf(n + 0x28, on ? (r.kind == 1 ? h.lt : 1.0f) : 0.0f); vm_base[n + 0x2C] = on; vm_base[n + 0x2D] = edge; }
        else { vm_base[n + 0x28] = on; vm_base[n + 0x29] = edge; }
    }
}

/* func_00355C70(flight input, dt, read): the player's flight actions, once per frame. The input object is part of the
 * flight controller, 0x150 bytes in. */
LairStick lair_stick;
void func_00355C70(ppu_context* ctx)
{
    const uint32_t in = (uint32_t)ctx->gpr[3], ctl = in - 0x150, pad = g_r32(g_r32(in + 4) + 0xC);
    float dt = (float)ctx->fpr[1]; dt = dt < .001f ? .001f : dt > .1f ? .1f : dt;
    func_00355C70_lifted(ctx);
    if (pad) return;
    lair_stick = { fabsf(g_rf(in + 0x2D4)) > .02f, fabsf(g_rf(in + 0x2C8)) > .02f };
    /* The game's own levelling out (beyond these angles of climb and dive, abruptly) is left to flight.cpp. */
    static uint32_t who; static float lo, hi; const float l = g_rf(ctl + 0x52C), u = g_rf(ctl + 0x530);
    const bool changed = who != ctl;
    if (changed || l != -90 || u != 90) { who = ctl; lo = l; hi = u; }
    const bool own = lair_set[S_CONTROLS] != 0; g_wf(ctl + 0x52C, own ? -90 : lo); g_wf(ctl + 0x530, own ? 90 : hi);
    float turn = g_rf(in + 0x2D4), pitch = g_rf(in + 0x2C8); if (lair_set[S_INVERT_FLY]) pitch = -pitch;
    static float ease, ease_v, climb, climb_v; const uint32_t state = g_r32(ctl + 0x574), grip = g_r32(ctl + 0xCCC);
    const bool fly = own && (state == 0 || state == 3 || state == 6 || state == 7) && (grip == 0 || grip == 6);
    /* A stick held through a grapple or a change of controller shouldn't
     * send the dragon turning after it's already been released. */
    if (!fly || changed) ease = climb = ease_v = climb_v = 0;
    if (fly) {
        auto smooth = [](float x) { x = x < 0 ? 0 : x > 1 ? 1 : x; return x * x * (3 - 2 * x); };
        /* A thumb never pushes exactly sideways: what a firm push has of the other axis by accident does not count. */
        HostPad h; lair_host_pad_peek(&h); const float m = sqrtf(turn * turn + pitch * pitch);
        if (h.kind != HK_KEYBOARD) {
            /* The stick curve is already applied. Bring up the middle of
             * the travel for aiming without changing the dead zone, angle
             * or full speed. Leave a player-selected linear stick linear. */
            const float gain = 1 + .32f * (lair_set[S_CURVE] / 100.f) * fmaxf(0, 1 - m);
            turn *= gain; pitch *= gain;
        }
        if (h.kind != HK_KEYBOARD && m > .3f) {
            const float w = m < .7f ? (m - .3f) / .4f : 1, length = hypotf(turn, pitch), a = fabsf(turn) / length, b = fabsf(pitch) / length;
            turn *= 1 - w * (1 - smooth((a - .05f) / .09f)); pitch *= 1 - w * (1 - smooth((b - TUNE("cross", .08f)) / .14f));
        }
        const bool use_t = fabsf(turn) > .02f, use_p = fabsf(pitch) > .02f;
        /* The push eases in, and a turn eases out while the wings come level: the longer the more the dragon is banked. */
        auto follow = [dt](float& v, float& speed, float goal, float time) {
            const float w = 2 / time, d = v - goal, q = (speed + w * d) * dt, e = expf(-w * dt); speed = (speed - w * q) * e; v = goal + (d + q) * e; };
        /* Cut the old spring's momentum when the thumb changes direction.
         * A deliberate reversal should cross centre sooner than a new turn. */
        const float bank = fminf(fabsf(g_rf(ctl + 0x98)) / .873f, 1);
        if ((turn - ease) * ease_v < 0) ease_v = 0;
        if ((pitch - climb) * climb_v < 0) climb_v = 0;
        const float response = turn * ease < 0 ? TUNE("reverse", .043f) :
            fabsf(turn) >= fabsf(ease) ? TUNE("easein", .078f) : TUNE("easeout", .04f) + TUNE("easebank", .025f) * bank;
        const float fine = h.kind == HK_KEYBOARD ? 1 : .6f + .4f * smooth(m / .6f);
        follow(ease, ease_v, turn, response * (fabsf(turn) > fabsf(ease) ? fine : 1));
        if (turn == 0 && fabsf(ease) < .004f) ease = ease_v = 0;                       /* exactly 0: the game then stops the turn at once */
        follow(climb, climb_v, pitch, pitch * climb < 0 ? .035f : fabsf(pitch) >= fabsf(climb) ? TUNE("easepitch", .055f) * fine : .025f);
        if (pitch == 0 && fabsf(climb) < .004f) climb = climb_v = 0;
        turn = ease; pitch = climb;
        const bool helped = lair_camera_steer(&turn, &pitch);
        lair_stick = { use_t || helped, use_p || helped };
        /* The steepest climb and dive (60 degrees) are reached softly. */
        const float most = g_rf(g_r32(ctl + 0x24) + 8) * .0174533f, at = g_rf(ctl + 0x4F0), room = (pitch > 0 ? most + at : most - at) / .22f;
        pitch *= room < .04f ? .04f : room < 1 ? room : 1;
    }
    if (!fly) lair_camera_steer(&turn, &pitch);
    g_wf(in + 0x2D4, turn); g_wf(in + 0x2C8, pitch);
    /* Two places read the tilt and the shaking of the controller themselves, with nothing for a pad without the sensor:
     * in a skydive (+E38 = 2, cPunch_actn_plForceSkydive) the tilt steers the fall (001A97C4), and the view shakes with the
     * controller while the dragon tears at a beast (+CCC = 5, 001A35D8). The left stick does both. Elsewhere the tilt
     * stays 0: the game's camera would take it off the right stick. */
    if (g_r32(ctl + 0xE38) == 2) { g_wf(in + 0x2E0, turn); g_wf(in + 0x2EC, pitch); }
    if (grip == 5) { HostPad h; lair_host_pad_peek(&h); if (!away(h)) { g_wf(in + 0x358, h.lx); g_wf(in + 0x364, h.ly); } }
}
