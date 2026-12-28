/* The camera.
 *
 * The game computes a camera for every situation and hands the one in use to the renderer (func_002A3D38). In flight the
 * port puts its own in that place: it stays behind the dragon without the original's third of a second of delay, keeps
 * the dragon at the same height of the picture in climbs and dives, turns freely around it with the right stick or the
 * mouse and comes back by itself. The game's camera goes on underneath: its place is restored before the game looks at
 * it again, so nothing it decides from it changes. */
#include "lair.h"
#include "settings.h"
#include "host_input.h"
#include "camera.h"
#include "flight_motion.h"
#include "lockon.h"
#include "tune.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

void func_002A3D38_lifted(ppu_context* ctx);
void func_002C25D8_lifted(ppu_context* ctx);
void func_0019E384_lifted(ppu_context* ctx);

static const float PI = 3.14159265f;
static V3 g_v3(uint32_t ea) { return { g_rf(ea), g_rf(ea + 4), g_rf(ea + 8) }; }
static void g_put(uint32_t ea, V3 v) { g_wf(ea, v.x); g_wf(ea + 4, v.y); g_wf(ea + 8, v.z); }
static float wrap(float a) { while (a > PI) a -= 2 * PI; while (a < -PI) a += 2 * PI; return a; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* A value that follows another like a critically damped spring; time = roughly how long it takes, most = its highest speed
 * (0: none). With a goal almost exactly behind, an angle goes on the way round it has begun. */
struct Follow {
    float v = 0, speed = 0;
    void to(float goal, float time, float dt, bool angle = false, float most = 0)
    {
        if (time < .001f) { v = goal; speed = 0; return; }
        const float w = 2 / time, x = w * dt, e = 1 / (1 + x + .48f * x * x + .235f * x * x * x);
        float d = angle ? wrap(v - goal) : v - goal;
        if (most > 0) { if (angle && fabsf(d) > 2.7f && speed * d > 0) d -= copysignf(2 * PI, d); d = clampf(d, -most * time, most * time); }
        const float to = v - d, t = (speed + w * d) * dt;
        speed = (speed - w * t) * e; v = to + (d + t) * e; if (angle) v = wrap(v);
    }
    void set(float x) { v = x; speed = 0; }
};

static struct {
    uint32_t ctl; ULONGLONG seen, drawn; float dt;
    uint32_t cam; uint8_t kept[0x60]; float kept_fov;                  /* the game's own values while ours are in their place */
    bool on; Follow push, kick, close, ahead_y, ahead_p; float was_v, calm_for; Follow yaw, pitch, roll, dist, high, reach, share, fov, look_y, look_p, turn_y, turn_p, body[3]; float was_y, was_p, rate_y, rate_p, idle, free_for, impact; V3 at, eye, see;
    bool lock, unwind; Follow lead, rise; float was_b, was_e, round; Follow lock_y, lock_p; float flick_x, flick_y; bool flick_ready;
    V3 offset;
    float view_fov, view_bank, centre_for, avoid; uint64_t tracking, centre_target;
    bool centre_down; uint8_t centre_press;
} s;
static struct { V3 at; uint32_t node; ULONGLONG seen, asked, sought; } s_objective;
static struct { bool on; float y, p, dy, dp; ULONGLONG at; } s_aim;           /* mouse flight: where the player looks, absolute */
static volatile LONG s_recentre;

uint32_t lair_flight_controller(void) { return s.ctl && GetTickCount64() - s.seen < 2000 ? s.ctl : 0; }
float lair_camera_bank(void) { return lair_set[S_CAMERA] && s.on ? s.view_bank : 0; }
extern "C" float rsx_present_window_aspect(void);
void lair_camera_bounds(float& width, float& height)
{
    const uint32_t c = lair_flight_controller(), cam = c ? g_r32(c + 0xF84) : 0;
    const float v = lair_set[S_CAMERA] && s.on ? s.view_fov : cam ? g_rf(cam + 0x148) : 0;
    /* Same vertical angle and widening as the perspective pass in picture.cpp. */
    const float half = PI / 360, wide = 16.f / 9;
    const float aspect = lair_set[S_ASPECT] ? rsx_present_window_aspect() : wide;
    height = tanf((v > 5 && v < 150 ? v : 32.5f) * half) *
             tanf((54.8f + lair_set[S_FOV]) * half) / tanf(54.8f * half);
    width = height * (aspect > wide + .02f ? fminf(4, aspect) : wide);
}
bool lair_camera_view(float at[3], float ahead[3])
{
    if (!lair_set[S_CAMERA]) {                        /* the game's own */
        const uint32_t c = lair_flight_controller(), cam = c ? g_r32(c + 0xF84) : 0; if (!cam) return false;
        for (int i = 0; i < 3; i++) { at[i] = g_rf(cam + 0x190 + 4 * i); ahead[i] = g_rf(cam + 0x180 + 4 * i); } return true;
    }
    if (!s.on || !lair_camera_free()) return false;
    at[0] = s.eye.x; at[1] = s.eye.y; at[2] = s.eye.z; ahead[0] = s.see.x; ahead[1] = s.see.y; ahead[2] = s.see.z; return true;
}
bool lair_camera_free(void) { return GetTickCount64() - s.drawn < 200; }
void lair_camera_recentre(void) { s_recentre = 1; }
void lair_flight_seen(uint32_t c)
{
#ifdef LAIR_DEV
    if (TUNE("clog", 0) == 2 && s.on) { static int n; static float m; const float d = len(g_v3(g_r32(c + 0x80) + 0x30) - s.at); if (d > m) m = d; if (++n % 100 == 0) { printf("[camera] the dragon moved %.3f after the camera looked, at most, dt %.1f\n", m, s.dt * 1000); fflush(stdout); m = 0; } }
#endif
    if (s.ctl != c) {
        lair_lock_reset(); s_objective = {}; s.on = false; s_aim = {}; s.avoid = 0;
    }
    s.ctl = c; s.seen = GetTickCount64();
}

/* Mouse flight: the dragon turns towards the view, harder the further off it is. Keys (or a stick) win. */
bool lair_camera_steers(void) { return s_aim.on && GetTickCount64() - s_aim.at < 200; }
static float s_tail, s_brake; static ULONGLONG s_brake_at;
float lair_camera_brake(void) { return GetTickCount64() - s_brake_at < 100 ? s_brake : 0; }
bool lair_camera_steer(float* turn, float* pitch)
{
    s_brake = 0;
    if (!lair_set[S_CONTROLS]) { s_aim.on = false; s_tail = 0; return false; }
    HostPad h; lair_host_pad_peek(&h); if (lair_ui_open || h.menu_input) { h.lx = h.ly = h.rx = h.ry = 0; h.held = 0; }
    const uint32_t ctl = lair_flight_controller();
    const uint32_t state = ctl ? g_r32(ctl + 0x574) : 99; const float dt = clampf(s.dt, .001f, .1f), push = sqrtf(h.lx * h.lx + h.ly * h.ly);
    s.avoid *= expf(-dt / .26f);
    const bool keys = push > .05f, free_ = state == 0 || state == 3 || state == 6 || state == 7;                 /* 7: a dive steeper than 35 degrees */
    float t[3]; const bool target = lair_lock_target(t);
    /* A flick: the next target that way. A stick that was out already when the lock began is not one. */
    static bool out; static float locked_for; const float side_push = sqrtf(h.rx * h.rx + h.ry * h.ry); locked_for = target ? locked_for + dt : 0;
    if (side_push > .65f && !out) { out = true; if (locked_for > .15f && (lair_set[S_LOCK_VIEW] || !lair_set[S_CAMERA])) lair_lock_flick(h.rx, -h.ry); } else if (side_push < .3f) out = false;
    /* Locked on, the dragon turns towards the target; the player's push is added, and the more he pushes the less the help
     * does. Close by it flies straight on, past the target, and comes round again; it does not dive into the ground. */
    static struct { bool on, beside; float help, turn, pitch, track, was, lead, fire, side; } a;
    const uint32_t geo = ctl ? g_r32(ctl + 0x80) : 0;
    const uint32_t grip = ctl ? g_r32(ctl + 0xCCC) : 0;
    if (lair_set[S_LOCK_STEER] && ctl && geo && free_ && target && (!grip || grip == 6) &&
        !vm_base[ctl + 0x5A0] && !vm_base[ctl + 0x760] && !lair_ui_open && !h.menu_input) {
        auto smooth = [](float x) { x = clampf(x, 0, 1); return x * x * (3 - 2 * x); };
        const V3 d = V3{ t[0], t[1], t[2] } - g_v3(geo + 0x30); const float n = len(d) + .01f, yaw = g_rf(ctl + 0x94), nose = g_rf(ctl + 0x90), speed = g_rf(ctl + 0xE0);
        const float bearing = atan2f(d.x, d.z), off = wrap(bearing - yaw), near_ = smooth((n - TUNE("locknear", 45)) / 45);
        static uint64_t tracking;
        if (!a.on || tracking != lair_lock_key()) {
            tracking = lair_lock_key(); a = {}; a.on = true; a.was = bearing; a.track = near_; s_tail = s_brake = 0;
        }
        s_aim.on = false; const float step = wrap(bearing - a.was); a.was = bearing;                       /* how fast the target moves across */
        if (fabsf(step) < .3f) a.lead += (clampf(step / dt, -2, 2) - a.lead) * (1 - expf(-dt / .1f));
        a.fire += ((h.held & H_X ? 1 : 0) - a.fire) * (1 - expf(-dt / .1f));
        /* Within its own turning circle it could only fly rings around the target: it goes on until there is room to come back. */
        const float room = TUNE("lockroom", 2.2f); a.beside = a.beside ? fabsf(off) > .7f && n < speed * (room + .4f) : fabsf(off) > .9f && n < speed * room;
        s_tail = a.beside ? s_tail + dt : 0;                                                       /* one that stays on the tail: brake, turn on it, let it fly by */
        const bool tail = s_tail > TUNE("tailwait", .7f) && h.rt < .1f; if (!tail) a.side = 0; else if (!a.side || fabsf(off) < 2.2f) a.side = off > 0 ? 1.0f : -1.0f;
        a.track += ((a.beside ? 0 : near_) - a.track) * (1 - expf(-dt / .15f));
        /* down only as steep as it can still pull out of above a target on the ground */
        float gp = -asinf(clampf(d.y / n, -1, 1)); if (gp > 0) gp = fminf(gp, asinf(clampf((-d.y - 12) / (speed * 1.3f + 1), 0, 1)));
        const float k = TUNE("lockk", 1.8f) + TUNE("lockfire", .6f) * a.fire, rate = 1.22f * lair_set[S_TURN_SPEED] / 100;
        const float gt = tail ? -a.side : clampf(-(off * k + TUNE("lockahead", .8f) * a.lead / rate), -1, 1) * a.track;
        const float gn = clampf(-(gp - nose) * k, -.8f, .8f) * a.track + clampf(nose * 1.5f, -.5f, .5f) * (1 - a.track), f = 1 - expf(-dt / .06f);
        a.turn += (gt - a.turn) * f; a.pitch += (gn - a.pitch) * f;
        float want = 1 - smooth((push - .08f) / .42f); want = fmaxf(want, .25f * a.fire * (1 - smooth((push - .6f) / .3f)));
        a.help += (want - a.help) * (1 - expf(-dt / (want < a.help ? .04f : .3f)));
        a.help = fminf(a.help, 1 - smooth((push - .35f) / .4f));   /* a firm correction wins on this very tick */
        /* Don't keep steering into the obstacle the body just avoided.
         * Only the automatic contribution fades, never the player's input. */
        a.help = fminf(a.help, 1 - ramp(s.avoid * 2));
        if (tail && a.help > .5f) { s_brake = clampf((s_tail - .7f) * 3, 0, 1) * clampf((speed - 55) / 25, 0, 1); s_brake_at = GetTickCount64(); }
        *turn = clampf(*turn + a.turn * a.help, -1, 1); *pitch = clampf(*pitch + a.pitch * a.help, -1, 1);
        return a.help > .05f;
    }
    a.on = false; s_tail = 0;
    /* While locked, a mouse swipe belongs only to target selection. Without
     * this, it steered towards the enemy even with Lock-On Steering off. */
    if (s.on && s.lock) { s_aim.on = false; return false; }
    /* Mouse flight goes on after a dash or a dodge, and eases back in. After a half turn the old aim lies behind: it flies straight
     * on until the mouse moves. A stall or a pause does not end it: then the view is old, but still ours. */
    static float back = 1; const bool move = (state >= 0xA && state <= 0xD) || state == 0x12 || state == 0x13;
    if (state == 0x14) back = 0;
    if (move && s_aim.on && !keys) { s_aim.at = GetTickCount64(); back = 0; return false; }
    if (!lair_set[S_MOUSE_STEER] || h.kind != HK_KEYBOARD || !(lair_camera_free() || (s_aim.on && s.on)) || (h.held & H_R3) || keys || !free_) { s_aim.on = false; return false; }
    if (!s_aim.on) { if (!s_aim.dy && !s_aim.dp) return false; s_aim.on = true; }              /* begins with the first move of the mouse */
    s_aim.at = GetTickCount64();
    const float k = TUNE("aimk", 3.2f), dy = wrap(s_aim.y - s.was_y), dp = s_aim.p - s.was_p;
    back = fminf(back + dt / .25f, 1); const float in = back * back * (3 - 2 * back);
    *turn = clampf(-dy * k, -1, 1) * in; *pitch = clampf(-dp * k, -1, 1) * in;
    return true;
}

static void restore(void) { if (s.cam) { memcpy(vm_base + s.cam + 0x160, s.kept, sizeof s.kept); g_wf(s.cam + 0x148, s.kept_fov); s.cam = 0; } }

/* func_002189FC(HUD's arrow): the nearest objective is at +0x54. The arrow
 * may change every frame. Keep the chosen one steady during a held look. */
uint32_t lair_camera_objective()
{
    const auto& o = s_objective;
    return s.on && lair_set[S_CAMERA] && o.sought && GetTickCount64() - o.sought < 180 ? o.node : 0;
}
void func_002189FC_lifted(ppu_context*);
void func_002189FC(ppu_context* ctx)
{
    const uint32_t arrow = (uint32_t)ctx->gpr[3];
    func_002189FC_lifted(ctx);
    const uint32_t o = g_r32(arrow + 0x54), node = o ? g_r32(o + 8) : 0;
#ifdef LAIR_DEV
    static uint32_t was = 1; static ULONGLONG last; const ULONGLONG t = GetTickCount64();
    if (o != was || t - last > 1000) { const V3 p = node ? g_v3(node + 0xA0) : V3{}; printf("[arrow] t %llu after %llu ms: objective %08X, node %08X at %.0f %.0f %.0f\n", t % 1000000, t - last, o, node, p.x, p.y, p.z); was = o; }
    last = t;
#endif
    if (node && (!lair_camera_objective() || node == s_objective.node)) {
        s_objective.node = node; s_objective.at = g_v3(node + 0xA0); s_objective.seen = GetTickCount64();
    }
}

/* The arrow is only worked out while it shows. Asked for with the button, the nearest objective is looked up in the same
 * list: func_002DB778(objectives, player, array, 2), an array of pointers that belongs to the caller. */
void func_002DB778(ppu_context*); void func_0044C1FC(ppu_context*);
static void find_objective(const ppu_context* ctx)
{
    const ULONGLONG now = GetTickCount64(); if (now - s_objective.asked < 250) return; s_objective.asked = now;
    const uint32_t manager = g_r32(g_r32(0xB529AC - 0x7FE0)); if (!manager) return;
    GuestCall c(ctx); const uint32_t array = (uint32_t)c.gpr[1] - 0x100; c.gpr[1] -= 0x400;
    g_w32(array, 0); g_w32(array + 4, 0); g_w32(array + 8, 0); g_w32(array + 12, 0x10);
    c.gpr[3] = manager; c.gpr[4] = 0; c.gpr[5] = array; c.gpr[6] = 2; func_002DB778(&c);
    const uint32_t list = g_r32(array), n = g_r32(array + 4); float best = 1e30f;
    const uint32_t keep = lair_camera_objective();
    for (uint32_t i = 0; i < n && i < 64; i++) {
        const uint32_t o = g_r32(list + i * 4), node = o ? g_r32(o + 8) : 0; if (!node) continue;
        const V3 at = g_v3(node + 0xA0); const float d = len(at - s.at);
        if (d < best || node == keep) {
            best = d; s_objective.at = at; s_objective.seen = now; s_objective.node = node;
            if (node == keep) break;
        }
    }
#ifdef LAIR_DEV
    printf("[objective] %u in the list, nearest %.0f away\n", n, n ? best : 0); fflush(stdout);
#endif
    if (list) { c.gpr[3] = list; func_0044C1FC(&c); }
}

/* The right stick and the mouse turn the view around the dragon: at once and without drift. Left alone, it returns
 * behind the dragon. */
static void look(const ppu_context* ctx, float dt, bool about, V3 goal)
{
    HostPad h; lair_host_pad_peek(&h); float mx, my; lair_host_mouse(&mx, &my);
    const bool blocked = lair_ui_open || h.menu_input || (h.held & H_L3);
    if (lair_ui_open || h.menu_input) h.rx = h.ry = mx = my = 0;
    if (about && lair_set[S_CONTROLS] && lair_set[S_MOUSE_STEER]) mx = my = 0;          /* mouse flight: the hand never quite rests, and would hold up the swing round with the half turn */
    const float count = lair_set[S_MOUSE_SPEED] / 100.0f * .0022f; mx *= count; my *= count;
    const float speed = lair_set[S_LOOK_SPEED] / 100.0f, inv = lair_set[S_INVERT_LOOK] ? -1.0f : 1.0f;
    const float ease = 1 - expf(-dt / TUNE("lookease", .045f));
    s.rate_y += (h.rx * speed * TUNE("looky", 3.3f) - s.rate_y) * ease;
    s.rate_p += (h.ry * speed * inv * TUNE("lookp", 2.0f) - s.rate_p) * ease;
    const float dy = -s.rate_y * dt - mx, dp = s.rate_p * dt + my * inv;
    float t[3];
    const bool tracking = lair_lock_target(t) && lair_set[S_LOCK_VIEW] && !about;
    /* R3 is a contextual camera action. Remember a tap even between frames,
     * but never carry it across a menu, a settings chord or a change of lock. */
    const bool now3 = !blocked && (h.held & H_R3);
    const bool pressed = h.presses[9] != s.centre_press; s.centre_press = h.presses[9];
    const uint64_t key = tracking ? lair_lock_key() : 0;
    if (!s.centre_down && (now3 || pressed)) { s.centre_for = 0; s.centre_target = key; }
    const bool tap = !blocked && !now3 && (s.centre_down || pressed) && s.centre_for < .3f && s.centre_target == key;
    s.centre_down = now3;
    if (now3) s.centre_for += dt;
    const bool held = now3 && s.centre_for >= .3f;
    const bool centre = InterlockedExchange(&s_recentre, 0) != 0 || tap;
    s_aim.dy = -mx; s_aim.dp = my * inv;
    const float top = -1.15f - s.pitch.v, bottom = 1.3f - s.pitch.v;        /* the view's own limits: nothing is stored beyond them, so the stick always answers */
    if (tracking) {
        if (tap && lair_set[S_CONTROLS]) lair_lock_cycle();
        const bool peek = held && s.centre_target == key && lair_set[S_CONTROLS];
        const V3 d = V3{ t[0], t[1], t[2] } - s.at;
        const float n = len(d), flat = hypotf(d.x, d.z), elevation = -atan2f(d.y, flat);
        if (!s.lock || s.tracking != lair_lock_key()) {
            s.lock = true; s.tracking = lair_lock_key();
            s.lock_y.set(wrap(s.yaw.v + s.look_y.v)); s.lock_p.set(s.pitch.v + s.look_p.v);
            s.flick_x = s.flick_y = 0; s.flick_ready = false;
            s.was_b = flat > 5 ? atan2f(d.x, d.z) : s.lock_y.v; s.was_e = elevation;
            s.lead.set(0); s.rise.set(0);
        }
        /* Looking straight down at a passing ship, a few inches of sideways
         * motion can flip the bearing by 180 degrees. Hold the horizon until
         * the target is clear and follow elevation independently. */
        const float bearing = flat > 4 ? atan2f(d.x, d.z) : s.was_b;
        const float step = wrap(bearing - s.was_b), climb = elevation - s.was_e;
        s.was_b = bearing; s.was_e = elevation;
        const float clear = ramp((flat - 4) / 24);
        const float by = wrap(s.lock_y.v + wrap(bearing - s.lock_y.v) * clear);
        auto predict = [dt](Follow& v, float change, float cap) {
            const float rate = change / dt;
            if (fabsf(change) > .45f || rate * v.v < 0) v.set(0);
            v.to(fabsf(change) > .45f ? 0 : clampf(rate, -cap, cap), .1f, dt);
            return clampf(v.v * TUNE("lockahead2", .24f), -.23f, .23f);
        };
        const float k = ramp((n - 30) / 60);
        const float yaw_lead = predict(s.lead, step, 3) * k * clear;
        const float pitch_lead = predict(s.rise, climb, 1.5f) * k;
        /* The eye is above and behind the dragon. Compensate for this at
         * short range so the mark clears the saddle, even at a long zoom. */
        const float above = TUNE("lockdown", .065f);
        const float lift = asinf(clampf((s.high.v * cosf(above) + s.dist.v * sinf(above)) / fmaxf(n, 1), 0, .23f));
        const float tm = TUNE("lockview", .28f), most = TUNE("lockturn", 2.6f) * clampf((n - 20) / 50, .25f, 1);
        s.lock_y.to(peek ? s.yaw.v : by + yaw_lead, tm, dt, true, peek ? 3.6f : most);
        s.lock_p.to(peek ? s.pitch.v : clampf(elevation + above + lift + pitch_lead, -1.1f, 1.2f), tm, dt, false, peek ? 3 : fmaxf(1.4f, most));
        s.look_y.set(wrap(s.lock_y.v - s.yaw.v)); s.look_p.set(s.lock_p.v - s.pitch.v); s.idle = 0; s_aim.y = s.lock_y.v; s_aim.p = s.lock_p.v;
        s.rate_y = s.rate_p = s_aim.dy = s_aim.dp = 0;
        s_aim.on = false;
        s.look_y.speed = s.lock_y.speed - s.yaw.speed; s.look_p.speed = s.lock_p.speed - s.pitch.speed;              /* let go in mid-swing, the view runs out instead of stopping dead */
        const float fade = expf(-dt / .12f), gain = .12f * (1 - fade) / dt;
        s.flick_x = s.flick_x * fade + mx * gain;
        s.flick_y = s.flick_y * fade - my * gain;
        const float swipe = hypotf(s.flick_x, s.flick_y);    /* same threshold for diagonals and across frame rates */
        if (!s.flick_ready) s.flick_ready = swipe < .08f; else if (swipe > TUNE("flick", .22f)) { lair_lock_flick(s.flick_x, s.flick_y); s.flick_ready = false; }
        return;
    }
    if (s.lock) { s.lock = false; s.idle = 1.15f; s.unwind = true; }
    if (centre) { s_aim = {}; s.rate_y = s.rate_p = 0; }
    if (lair_camera_steers()) {                                        /* the view is where the mouse put it, whatever the dragon does */
        s_aim.y = wrap(s.was_y + clampf(wrap(s_aim.y + dy - s.was_y), -1.4f, 1.4f)); s_aim.p = clampf(s_aim.p + dp, -1.2f, 1.2f);
        s.look_y.set(wrap(s_aim.y - s.yaw.v)); s.look_p.set(s_aim.p - s.pitch.v); s.idle = 0; return;
    }
    const bool used = fabsf(h.rx) + fabsf(h.ry) > .02f || mx || my;
    if (used || fabsf(s.look_y.v) + fabsf(s.look_p.v) < .02f) s.unwind = false;
    s.idle = used ? 0 : s.idle + dt; if (!lair_set[S_LOOK_BACK] && s.idle < 50 && !s.unwind) s.idle = 0;
    s.look_y.v = about ? s.look_y.v + dy : wrap(s.look_y.v + dy); s.look_p.v = clampf(s.look_p.v + dp, top, bottom);
    if (centre) s.idle = 100;
    if (used) s_objective.sought = 0;
    if (held && !s.centre_target && !used && !about) {
        find_objective(ctx);
        if (s_objective.node && GetTickCount64() - s_objective.seen < 750) {
            s_objective.sought = GetTickCount64();
            const V3 d = s_objective.at - (s.at + V3{ 0, 5, 0 }); goal = d * (1 / (len(d) + .01f)); goal.y -= TUNE("goaldown", .09f);
        }
        const float gt = TUNE("goaltime", .35f), gy = wrap(atan2f(goal.x, goal.z) - s.yaw.v), gp = clampf(-asinf(clampf(goal.y, -1, 1)) - s.pitch.v, top, bottom), most = TUNE("goalturn", 3.2f);
        s.look_y.to(gy, gt, dt, true, most); s.look_p.to(gp, gt, dt, false, most); s.idle = 60; return;
    }
    if (!about) s.round = 0;                                              /* the half turn: round the side the view is on already */
    if (about && !used) { if (!s.round) s.round = s.look_y.v < -.05f ? -PI : PI; s.look_y.to(s.round, TUNE("about", .9f), dt); s.idle = 60; return; }
    /* Back behind the dragon: at once for R3 (100), quickly after a half turn (60), else after a moment, a shorter one while the player steers hard. */
    const float push = clampf((fmaxf(fabsf(h.lx), fabsf(h.ly)) - .2f) / .6f, 0, 1), wait = h.kind == HK_KEYBOARD ? 1.1f : TUNE("backwait", 1.3f) - TUNE("backpush", .75f) * push;
    if (s.idle > wait) {
        const float bt = s.idle >= 100 ? .25f : s.idle > 50 ? TUNE("backround", .45f) : TUNE("backtime", .7f), most = s.idle > 50 ? TUNE("quickturn", 4.2f) : TUNE("backturn", 2.4f);
        s.look_y.to(0, bt, dt, true, most); s.look_p.to(0, bt, dt, true, most);
    } else if (used) s.look_y.speed = s.look_p.speed = 0;
    else { const float f = expf(-dt / .12f); s.look_y.v = wrap(s.look_y.v + s.look_y.speed * dt); s.look_p.v = clampf(s.look_p.v + s.look_p.speed * dt, top, bottom); s.look_y.speed *= f; s.look_p.speed *= f; }
    s_aim.y = wrap(s.yaw.v + s.look_y.v); s_aim.p = s.pitch.v + s.look_p.v;
}

/* From the dragon outwards, the camera stops at whatever is in the way: how far it can go of the way it wants to. One
 * sweep of a small ball (func_002D0FEC); the game's own collide-and-slide loops for ever when it starts inside something. */
static V3 cross(V3 a, V3 b);
#ifdef LAIR_DEV
static V3 s_rider;
#endif
float lair_sweep(const ppu_context* ctx, uint32_t ctl, V3 from, V3 dir, float want, float ball, V3* normal, uint32_t flight_filter)
{
    GuestCall c(ctx); const uint32_t m = (uint32_t)((c.gpr[1] - 0x300) & ~0xFull);
    memset(vm_base + m, 0, 0x100); g_put(m, from);
    c.gpr[1] = m - 0x100; c.fpr[1] = ball;
    if (flight_filter) {
        /* 0019B4CC uses the flight collision mask and a start/end pair.
         * Both wrappers return the same 005CEBC4 contact record. */
        g_put(m + 0x10, from + dir * want);
        c.gpr[3] = m; c.gpr[4] = m + 0x10; c.gpr[6] = flight_filter; c.gpr[7] = m + 0x20; c.gpr[8] = 1;
        func_0035E628(&c);
    } else {
        const uint32_t camera = g_r32(ctl + 0xF84), hull = camera ? g_r32(camera + 0x1478) : 0;
        if (!hull) return want;
        g_put(m + 0x10, dir);
        c.gpr[3] = hull; c.gpr[4] = m; c.gpr[5] = m + 0x10; c.gpr[6] = m + 0x10; c.gpr[7] = 0; c.gpr[8] = m + 0x20; c.fpr[2] = want;
        func_002D0FEC(&c);
    }
    if (!(uint32_t)c.gpr[3]) return want;
#ifdef LAIR_DEV
    static ULONGLONG t; if (TUNE("hlog", 0) && GetTickCount64() - t > 200) { t = GetTickCount64(); printf("[hit] want %.1f from %.1f %.1f %.1f:", want, from.x, from.y, from.z);
        for (int i = 0; i < 0xD0; i += 4) { const uint32_t w = g_r32(m + 0x20 + i); if (w) printf(" +%X:%.4g/%X", i, g_rf(m + 0x20 + i), w); } printf("\n"); fflush(stdout); }
#endif
    const float fraction = g_rf(m + 0x20 + 0x60);
    if (!(fraction >= 0 && fraction < 1)) return want;
    if (normal) {
        /* +40 is the sphere contact normal, even at triangle edges. +50
         * sometimes holds a face normal and sometimes unrelated data. */
        const V3 n = g_v3(m + 0x20 + 0x40);
        const float l = len(n);
        if (!(l > .9f && l < 1.1f)) return want;
        *normal = n * (1 / l);
    }
    return want * fraction;
}

/* Where the dragon's body really is. Half turns and dodges are animations that carry it far from the point the game moves
 * (up to 24 units); the rider shows how far. The beat of the wings alone (under 3) is not followed. */
static V3 body_shift(ppu_context* ctx, uint32_t c, V3 pos, V3 u, V3 f)
{
    GuestCall h(ctx); h.gpr[1] -= 0x400; h.gpr[3] = g_r32(c + 0x4BC); if ((int32_t)h.gpr[3] == -1) return { 0, 0, 0 };
    func_000D0B6C(&h); const uint32_t rider = (uint32_t)h.gpr[3]; if (!rider) return { 0, 0, 0 };
    const V3 o = g_v3(rider + 0xA0) - (pos + u * 3.9f + f * 1.9f); const float n = len(o), slack = TUNE("slack", 3);
#ifdef LAIR_DEV
    static V3 last; s_rider = { dot(o, cross(u, f)), dot(o, u), dot(o, f) }; if (TUNE("blog", 0)) { const V3 m = pos - last; printf("[body] st %u dt %.1f v*dt %.2f moved %.2f | rider off: fwd %.2f up %.2f side %.2f\n", g_r32(c + 0x574), s.dt * 1000, g_rf(c + 0xE0) * s.dt, len(m), dot(o, f), dot(o, u), dot(o, cross(u, f))); fflush(stdout); } last = pos;
#endif
    return n > slack && n < 45 ? o * (1 - slack / n) : V3{ 0, 0, 0 };
}

/* Built by 0017F798 and returned at 0016FCC8. The player and rider are
 * excluded, which matters when looking back through the wings. */
uint32_t lair_flight_filter()
{
    const uint32_t skip = g_r32(0xB50250 - 0x7E7C);
    return skip && g_r32(skip) ? skip : 0;
}

/* A deck or parapet can be solid to flight but transparent to the usual
 * camera query. Apply the same test to the final orbit and its wider preview. */
static float camera_path(const ppu_context* ctx, uint32_t c, V3 from, V3 dir, float distance, float radius)
{
    const float room = lair_sweep(ctx, c, from, dir, distance, radius);
    const uint32_t skip = lair_flight_filter();
    if (!skip || room < .01f || !TUNE("camdecks", 1)) return room;
    const float solid = lair_sweep(ctx, c, from, dir, room, radius, nullptr, skip);
#ifdef LAIR_DEV
    if (solid < room && TUNE("hlog", 0))
        printf("[obstacle] camera %.2f solid %.2f radius %.2f\n", room, solid, radius);
#endif
    return solid;
}

static float s_jolt, s_jolted;
void lair_camera_jolt(float angle) { if (angle > s_jolt) { s_jolt = angle; s_jolted = 0; } }
void lair_camera_approach(float strength)
{
    s.avoid = fmaxf(s.avoid, strength);
    if (s.on) s.impact = fmaxf(s.impact, strength);
}

static void flight(ppu_context* ctx, uint32_t cam)
{
    const uint32_t c = s.ctl, geo = g_r32(c + 0x80); const float dt = clampf(s.dt, .001f, .1f);
    V3 pos = g_v3(geo + 0x30); const V3 f = g_v3(geo + 0x20), r = g_v3(geo), u = g_v3(geo + 0x10), was = g_v3(cam + 0x190);
    const float speed = g_rf(c + 0xE0), yaw = atan2f(f.x, f.z), pitch = -asinf(clampf(f.y, -1, 1)), roll = atan2f(r.y, u.y);
    const uint32_t state = g_r32(c + 0x574); const bool hover = state == 6, about = state == 0x14;
    auto smooth = [](float x) { x = clampf(x, 0, 1); return x * x * (3 - 2 * x); };
    /* One framing from fast flight through the brake to the hover: 1 at 20 units a second, where the game lets the dragon hover, 0 from 45 on. */
    const float slow = hover ? 1 : 1 - smooth((speed - 20) / 25), fast = TUNE("near", 17) + clampf(speed / 180, 0, 1.3f) * TUNE("far", 8);
    const float size = lair_set[S_LOOK_DIST] / 100.0f, away = (fast + (TUNE("hovdist", 25) - fast) * slow) * size;
    if (!s.on || len(pos - s.at) > 60) {                              /* start from where the game's camera is */
        HostPad h; lair_host_pad_peek(&h);
        s.centre_press = h.presses[9]; s.centre_down = false; s_objective.sought = 0;
        s.free_for = s.impact = s_jolt = 0;
        s.offset = {};
        s.on = true; s_aim.on = false; s.at = pos; s.lock = s.unwind = false; s.idle = s.round = 0; s.was_y = yaw; s.was_p = pitch; s.turn_y.set(0); s.turn_p.set(0); for (Follow& b : s.body) b.set(0); s.high.set(TUNE("height", 5)); s.yaw.set(yaw); s.pitch.set(pitch); s.roll.set(0); s.dist.set(away); s.reach.set(1); s.share.set(1); s.look_y.set(0); s.look_p.set(0); s.rate_y = s.rate_p = 0; s.fov.set(g_rf(cam + 0x148)); s.push.set(0); s.kick.set(0); s.close.set(0); s.ahead_y.set(0); s.ahead_p.set(0); s.was_v = speed; s.calm_for = 0;
    }
    const V3 moved = body_shift(ctx, c, pos, u, f); const float ease = TUNE("bodylag", .15f);
    static ULONGLONG moved_at; if (state >= 0x12 && state <= 0x14) moved_at = lair_ms();
    if (const V3 d = pos - s.at; len(d) > 2 + speed * dt * 3) {
#ifdef LAIR_DEV
        printf("[camera] t %llu the dragon's point jumped %.1f at %.0f a second, state %X, dt %.0f\n", GetTickCount64() % 1000000, len(d), speed, state, dt * 1000); fflush(stdout);
#endif
        if (lair_ms() - moved_at < 500) { s.body[0].v -= d.x; s.body[1].v -= d.y; s.body[2].v -= d.z; }   /* the point jumped, the body did not */
    }
    s.at = pos;
    s.body[0].to(moved.x, ease, dt); s.body[1].to(moved.y, ease, dt); s.body[2].to(moved.z, ease, dt);
    pos = pos + V3{ s.body[0].v, s.body[1].v, s.body[2].v };
    /* The half turn: the dragon's animation turns first and its heading jumps at the end. The view swings round with the
     * animation, and the jump changes only what it is measured from. */
    const float jump = wrap(yaw - s.was_y);
    if (fabsf(jump) > 1.2f) { s.yaw.v = wrap(s.yaw.v + jump); s.look_y.v = wrap(s.look_y.v - jump); s.was_y = yaw; s.idle = 60; }
    /* The view follows smoothly, aimed as far ahead of the turn as the smoothing would fall behind it. */
    const float ty = wrap(yaw - s.was_y) / dt, tp = wrap(pitch - s.was_p) / dt; s.was_y = yaw; s.was_p = pitch;
    s.turn_y.to(clampf(ty, -4, 4), .1f, dt); s.turn_p.to(clampf(tp, -4, 4), .1f, dt);
    /* A sudden stop or a deflection shouldn't be extrapolated as a deliberate
     * turn. Let the horizon settle as the dragon recovers. */
    s.impact *= expf(-dt / .23f);
    if (!about && !hover && (s.was_v - speed > 10 + 250 * dt || fabsf(ty) > 4.5f || fabsf(tp) > 3.5f ||
        (!lair_stick.turn && fabsf(ty) > 2.8f))) s.impact = 1;
    /* The rate filter still remembers a dive when the ground guard levels
     * the nose. Stop predicting past the nose as the actual turn ends. */
    auto predict = [](float filtered, float rate) {
        return filtered * ramp(rate * filtered / (.02f + .6f * filtered * filtered));
    };
    const float lead_y = predict(s.turn_y.v, ty), lead_p = predict(s.turn_p.v, tp);
    const float lag = TUNE("lag", .16f) + .08f * s.impact, lead = TUNE("lead", .13f) * (1 - s.impact);
    s.yaw.to(yaw + lead_y * lead, lag, dt, true);
    const float p1 = pitch + clampf(lead_p * lead, -.17f, .17f);
    s.pitch.to(clampf(p1 * (p1 < 0 ? TUNE("climb", .88f) : TUNE("follow", .92f)), -1.25f, 1.25f), lag, dt, true);
    look(ctx, dt, about, g_v3(g_r32(c + 0xF84) + 0x180));
    /* The horizon leans with the bank as seen from where the view looks: not to the side, the other way round looking back. */
    const float lean = (TUNE("lean", .14f) + TUNE("leanfast", .03f) * ramp((speed - 60) / 120)) * (1 - .75f * s.impact);
    s.roll.to(clampf(roll, -1.2f, 1.2f) * lean * cosf(s.look_y.v) * (hover || s.lock ? .5f : 1), .3f, dt, true);
    /* Weight: the camera falls back a little when the dragon gains speed and closes in when it brakes. */
    float gain = (speed - s.was_v) / dt; s.was_v = speed; const bool dash = state >= 0xA && state <= 0xD;
    s.calm_for = state >= 0x12 && state <= 0x14 ? 0 : s.calm_for + dt; if (s.calm_for < .3f || fabsf(gain) > 400) gain = 0;
    const float part = (1 - slow) * (s.lock ? .5f : 1) * TUNE("weight", 1) * (1 - s.impact);
    s.push.to((dash ? 3 : clampf(gain * .05f, -1.2f, 3)) * part, .4f, dt); s.kick.to((dash ? 3 : clampf(gain * .03f, -1, 1.5f)) * part, dash ? .15f : .5f, dt);
    /* A locked target close by: further out and wider, so that both fit. */
    float foe[3]; s.close.to(s.lock && lair_lock_target(foe) ? 1 - smooth((len(V3{ foe[0], foe[1], foe[2] } - pos) - 50) / 110) : 0, 1, dt);
    const float far_ = away * (1 + TUNE("closeby", .22f) * s.close.v);
    s.dist.to(far_ + s.push.v * size, .5f, dt);
    s.fov.to(TUNE("fov", 37) + clampf((speed - 60) / 120, 0, 1) * TUNE("fovfast", 5) + 2 * s.close.v, .6f, dt);
    /* The dragon keeps its height in the picture at every speed, distance and width of view. */
    s.high.to(TUNE("pivot", 3.0f) + (TUNE("frame", .30f) + TUNE("framehov", .30f) * slow) * far_ * tanf(s.fov.v * PI / 360), .7f, dt);
    /* The view looks a little into the turn; the camera stays where it is, so the dragon moves to the outside. */
    const float calm = s.lock || about || hover || lair_camera_steers() ? 0 : (1 - s.impact) * (1 - ramp((fabsf(s.look_y.v) + fabsf(s.look_p.v)) / .35f));
    const float ahead = lead_y * TUNE("ahead", .075f);
    s.ahead_y.to(clampf(ahead, -.11f, .11f) * calm, ahead * s.ahead_y.v <= 0 ? .14f : .28f, dt);
    s.ahead_p.to(clampf(lead_p * TUNE("aheadp", .04f), -.05f, .05f) * calm, lead_p * s.ahead_p.v <= 0 ? .12f : .3f, dt);

    float y = s.yaw.v + s.look_y.v; const float cr = cosf(s.roll.v), sr = sinf(s.roll.v), hull = TUNE("hull", 1);
    V3 right = { cosf(y), 0, -sinf(y) }; V3 fwd, up, from, way; float p, full, can;
    /* Looking up from below brings the camera to the ground: it then rises along the ground as far as it must, instead of
     * creeping into the dragon. */
    auto place = [&](float share) {
        p = s.pitch.v + s.look_p.v; p = clampf(p < 0 ? p * share : p, -1.45f, 1.45f); const float cp = cosf(p);
        fwd = { sinf(y) * cp, -sinf(p), cosf(y) * cp };
        up = { fwd.y * right.z - fwd.z * right.y, fwd.z * right.x - fwd.x * right.z, fwd.x * right.y - fwd.y * right.x };
        from = pos + up * TUNE("pivot", 3.0f); way = pos + up * s.high.v - fwd * s.dist.v - from; full = len(way); way = way * (1 / full);
        return can = hull ? camera_path(ctx, c, from, way, full, TUNE("ball", 1.2f)) / full : 1;
    };
    float share = s.share.v; place(share);                                 /* one steady step a frame; between .8 and .9 it rests */
    if (s.pitch.v + s.look_p.v > -.05f) share = fminf(share + 1.5f * dt, 1);
    else if (can < .8f) share = fmaxf(share - 4 * dt * clampf((.8f - can) / .3f, .2f, 1), 0);
    else if (share < 1 && place(fminf(share + .15f, 1)) > .9f) share = fminf(share + 1.5f * dt, 1);
    if (share != s.share.v || (share < 1 && s.pitch.v + s.look_p.v <= -.05f)) place(share);
    s.share.set(share);
    /* Never behind what is in the way (hard); a wider ball sees it coming, so that the camera is mostly there already (soft).
     * It goes out again only after a moment, slowly. */
    /* If the pivot touches the wall, retry with a smaller sphere. Never
     * reuse last frame's distance through an obstruction, even for one frame. */
    float hard = can;
    if (hard < .05f) hard = camera_path(ctx, c, from, way, full, .35f) / full;
    /* The raised pivot itself can catch under a spar. Before rushing
     * into the dragon, try the same eye from the body centre. If necessary
     * move the eye a little around the edge. Only use a tested line, and
     * test the return path too as the offset decays. */
    if (hull && (hard < .68f || len(s.offset) > .05f) && TUNE("camclear", 1)) {
        const V3 goal = from + way * full;
        V3 shift = {};
        [[maybe_unused]] const float old = hard;
        [[maybe_unused]] bool moved_pivot = false;
        auto try_eye = [&](V3 bias, float gain) {
            const V3 path = goal + bias - s.at;
            const float d = len(path);
            if (d < 1) return;
            const V3 dir = path * (1 / d);
            const float clear = camera_path(ctx, c, s.at, dir, d, .75f) / d;
            if (clear < hard + gain) return;
            hard = clear; from = s.at; way = dir; full = d;
            shift = bias; moved_pivot = true;
        };
        if (len(s.offset) > .05f) try_eye(s.offset * expf(-dt / .16f), 0);
        if (hard < .68f) try_eye({}, .06f);
        if (hard < .68f) {
            const float step = fminf(4.5f, s.dist.v * .18f);
            try_eye(up * -step, .15f);
            if (hard < .68f) try_eye(right * step, .15f);
            if (hard < .68f) try_eye(right * -step, .15f);
            if (hard < .68f) try_eye(up * step, .15f);
        }
        s.offset = shift;
#ifdef LAIR_DEV
        if (moved_pivot && TUNE("hlog", 0))
            printf("[clearance] pivot %.3f centre %.3f offset %.2f\n", old, hard, len(shift));
#endif
    } else s.offset = {};
    float soft = hull ? fminf(hard, camera_path(ctx, c, from, way, full, TUNE("ball2", 2.6f)) / full) : 1;
    /* A nearby rail can touch only the wide preview. Limit how much
     * framing that hint alone may take away. The hard limit always wins. */
    soft = fmaxf(soft, hard - .22f);
    if (soft < s.reach.v) { s.reach.to(soft, .12f, dt); s.free_for = 0; } else if ((s.free_for += dt) > .2f) s.reach.to(soft, .6f, dt); else s.reach.speed = 0;
    if (s.reach.v > hard) s.reach.set(hard);
    const V3 at = from + way * (full * clampf(s.reach.v, 0, hard));

    s.cam = cam; memcpy(s.kept, vm_base + cam + 0x160, sizeof s.kept); s.kept_fov = g_rf(cam + 0x148);
    y += s.ahead_y.v; p = clampf(p + s.ahead_p.v, -1.45f, 1.45f);
    s.see = { sinf(y) * cosf(p), -sinf(p), cosf(y) * cosf(p) };            /* without the shaking, which is nobody's aim */
    s_jolted += dt; if ((s_jolt *= expf(-dt * 8)) < .0005f) s_jolt = 0;
    const float shake = s_jolt * ramp(s_jolted / .045f) * ramp(s.reach.v / .7f);
    y += shake * .45f * sinf(s_jolted * 35); p += shake * cosf(s_jolted * 29);
    right = { cosf(y), 0, -sinf(y) }; fwd = { sinf(y) * cosf(p), -sinf(p), cosf(y) * cosf(p) }; up = cross(fwd, right);
    g_put(cam + 0x160, right * cr + up * sr); g_put(cam + 0x170, up * cr - right * sr); g_put(cam + 0x180, fwd); g_put(cam + 0x190, at);
    g_wf(cam + 0x148, s.fov.v + s.kick.v);
    s.drawn = GetTickCount64(); s.eye = at;
#ifdef LAIR_DEV
    if (TUNE("clog", 0) == 3) {                                       /* every frame, for scripts/camlog.py */
        { const V3 d = s.at - at; printf("[off] t %llu st %u side %.1f high %.1f far %.1f | body %.1f %.1f %.1f moved %.1f %.1f %.1f v %.0f ccc %X dt %.0f rider %.1f %.1f %.1f view %.0f\n", GetTickCount64() % 1000000, state, dot(d, right), dot(d, up), dot(d, fwd), s.body[0].v, s.body[1].v, s.body[2].v, moved.x, moved.y, moved.z, speed, g_r32(c + 0xCCC), dt * 1000, s_rider.x, s_rider.y, s_rider.z, wrap(y - yaw) * 57.3f); }
        const V3 d = pos - at; printf("[cam] %.4f %u %.3f %.3f %.3f %.3f %.3f %.3f %.2f %.1f\n", dt, state, yaw * 180 / PI, pitch * 180 / PI, y * 180 / PI, p * 180 / PI,
            atan2f(dot(d, right), dot(d, fwd)) * 180 / PI, atan2f(dot(d, up), dot(d, fwd)) * 180 / PI, len(d), speed);
    }
    static ULONGLONG t; if (TUNE("clog", 0) && GetTickCount64() - t > 100) { t = GetTickCount64(); const V3 d = at - (from + way * full), e = was - pos;
        printf("[camera] dt %.1f blocked %.2f dist %.1f look %.2f %.2f game's %.1f %.1f %.1f\n", dt * 1000, len(d), s.dist.v, s.look_y.v, s.look_p.v, dot(e, r), dot(e, u), dot(e, f)); fflush(stdout); }
#endif
}

/* Clinging to a beast (+CCC other than 0 and 6) the dragon sits on something solid: the game's own camera shows that, as it does
 * the pursuit side by side with another dragon (+5A0) and the fight in the air (+760).
 * The game makes a new follow camera for every change of its flight mode (near enemies, in the open ...) and for a second
 * shows a blend between the two (class 10132A28); our view is the same in all of them and stays through the blend. */
static uint32_t s_follow;                                             /* the follow camera of the last picture that was ours */
static bool blending(uint32_t cam) { const uint32_t to = s.ctl ? g_r32(s.ctl + 0xF84) : 0; return to && to != s_follow && g_r32(cam) == 0x10132A28; }
static bool ours(uint32_t cam)
{
    if (!lair_set[S_CAMERA] || !TUNE("cam", 1) || !s.ctl || GetTickCount64() - s.seen > 2000) return false;
    const uint32_t grip = g_r32(s.ctl + 0xCCC); if ((grip != 0 && grip != 6) || vm_base[s.ctl + 0x5A0] || vm_base[s.ctl + 0x760]) return false;
    if (cam == g_r32(s.ctl + 0xF84)) { if (g_rf(cam + 0x124) != 0) return false; s_follow = cam; return true; }
    return blending(cam);
}

/* Between our camera and the game's the view glides instead of jumping. */
static struct { bool any, flying, mine; ULONGLONG at; V3 pos, eye, off, fwd, up, now_fwd, now_up; float fov, now_fov, left, time, side; } s_glide;
static V3 unit(V3 v) { const float n = len(v); return n > 1e-5f ? v * (1 / n) : v; }
static V3 cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
/* From one direction (k = 1) to another (k = 0) by heading and climb: straight across, two that are nearly opposite would whip
 * round in the middle, or have no direction at all there. side: the way round once begun is kept. */
static V3 between(V3 now, V3 old, float k, float& side)
{
    const float ln = len(now), lo = len(old); if (ln < .01f || lo < .01f) return now * (1 - k) + old * k;
    const float y1 = atan2f(now.x, now.z), p1 = asinf(clampf(now.y / ln, -1, 1)), p0 = asinf(clampf(old.y / lo, -1, 1)); float d = wrap(atan2f(old.x, old.z) - y1);
    if (fabsf(d) > 2 && side * d < 0) d += 2 * PI * side; else if (!side && fabsf(d) > .1f) side = d < 0 ? -1.0f : 1.0f;
    const float y = y1 + d * k, p = p1 + (p0 - p1) * k, l = ln + (lo - ln) * k; return { sinf(y) * cosf(p) * l, sinf(p) * l, cosf(y) * cosf(p) * l };
}
static void glide(ppu_context* ctx, uint32_t cam, bool mine)
{
    auto& g = s_glide; const ULONGLONG now = GetTickCount64(); const uint32_t geo = s.ctl && now - s.seen < 2000 ? g_r32(s.ctl + 0x80) : 0; const bool flying = lair_set[S_CAMERA] && geo != 0;
    V3 eye = g_v3(cam + 0x190), fwd = g_v3(cam + 0x180), up = g_v3(cam + 0x170); float fov = g_rf(cam + 0x148);
    if (flying) {
        const V3 pos = g_v3(geo + 0x30); V3 off = eye - pos;
        if (g.any && g.mine != mine && now - g.at < 1500 && (g.flying || g_r32(cam) == 0x10132A28)) {
            const V3 old = g.eye - (g.flying ? g.pos : pos); if (len(old - off) < 150) { g.left = 1; g.off = old; g.fwd = g.now_fwd; g.up = g.now_up; g.fov = g.now_fov; g.side = 0; g.time = TUNE("glide", .45f) + .5f * acosf(clampf(dot(g.fwd, fwd), -1, 1)) / PI; }
        }
        if (g.left > 0) {
            g.left -= clampf(s.dt, 0, .1f) / g.time; const float x = clampf(g.left, 0, 1), k = x * x * (3 - 2 * x);
            if (!s.cam) { s.cam = cam; memcpy(s.kept, vm_base + cam + 0x160, sizeof s.kept); s.kept_fov = fov; }
            fwd = unit(between(fwd, g.fwd, k, g.side)); off = between(off, g.off, k, g.side); up = up * (1 - k) + g.up * k; fov = fov * (1 - k) + g.fov * k;
            if (len(cross(up, fwd)) < .1f) up = { 0, 1, 0 };
            const V3 left = unit(cross(up, fwd)); up = cross(fwd, left); eye = pos + off;
            /* Two clear endpoints can have a wall between them during an
             * orbit. Protect the actual blend as we return to flight. */
            if (mine) {
                const V3 pivot = pos + up * TUNE("pivot", 3.0f), path = eye - pivot;
                const float distance = len(path);
                if (distance > .01f && TUNE("hull", 1)) {
                    const V3 dir = path * (1 / distance);
                    eye = pivot + dir * camera_path(ctx, s.ctl, pivot, dir, distance, .35f);
                }
                s.eye = eye;
                s.see = unit(between(s.see, g.fwd, k, g.side));
            }
            g_put(cam + 0x160, left); g_put(cam + 0x170, up); g_put(cam + 0x180, fwd); g_put(cam + 0x190, eye); g_wf(cam + 0x148, fov);
        }
        if (mine) {
            s.view_fov = fov;
            s.view_bank = atan2f(g_rf(cam + 0x164), up.y);
        }
        g.pos = pos;
    } else g.left = 0;
    g.any = true; g.flying = flying; g.mine = mine; g.at = now; g.eye = eye; g.now_fwd = fwd; g.now_up = up; g.now_fov = fov;
}

/* func_002A3D38(camera, renderer's camera): the camera in use sets the view. */
void func_002A3D38(ppu_context* ctx)
{
    const uint32_t cam = (uint32_t)ctx->gpr[3];
    if (cam != s.cam) restore();
    if (!s.cam) {                                                      /* else the same frame again */
        const bool mine = ours(cam); if (mine) flight(ctx, cam); else s.on = false;
        glide(ctx, cam, mine);
#ifdef LAIR_DEV
        static uint32_t was[4]; const uint32_t is[4] = { cam, mine, s.ctl ? g_r32(s.ctl + 0xE78) : 0, s.ctl ? g_r32(s.ctl + 0xCCC) : 0 };
        if (memcmp(was, is, sizeof is)) { if (g_r32(cam) == 0x10132A28) { printf("[blend] %08X:", cam); for (uint32_t o = 0; o < 0x1600; o += 4) { const uint32_t w = g_r32(cam + o); if (w >= 0x90000000 && w < 0x94800000 && !(w & 3)) { const uint32_t v = g_r32(w); if (v >= 0x10130000 && v < 0x10138000) printf(" +%X %08X(%08X)", o, w, v); } else if (o >= 0x100 && o < 0x160) printf(" +%X=%g", o, g_rf(cam + o)); } printf("\n"); }
            memcpy(was, is, sizeof is); printf("[view] t %llu camera %08X (%08X, follow %08X) %s, mode %X, grip %X, blend %.2f\n", GetTickCount64() % 1000000, cam, g_r32(cam), s.ctl ? g_r32(s.ctl + 0xF84) : 0, mine ? "ours" : "the game's", is[2], is[3], g_rf(cam + 0x124)); fflush(stdout); }
#endif
    }
    func_002A3D38_lifted(ctx);
}

/* func_002A3DBC(camera): a camera goes, with a change of flight mode or with the whole level. It gets its own place back while
 * it is still there: later its memory belongs to something else. */
void func_002A3DBC_lifted(ppu_context* ctx);
void func_002A3DBC(ppu_context* ctx)
{
    if (const uint32_t cam = (uint32_t)ctx->gpr[3]) { if (cam == s.cam) restore(); if (cam == s_follow) s_follow = 0; }
    func_002A3DBC_lifted(ctx);
}

/* func_002C25D8(cameras, dt): every camera's next step. */
void func_002C25D8(ppu_context* ctx) { restore(); if (const float slow = TUNE("slow", 0)) Sleep((DWORD)slow); s.dt = (float)ctx->fpr[1]; func_002C25D8_lifted(ctx); }

/* func_0019E384(flight controller, camera, ...): what the flight wants from the game's camera. */
void func_0019E384(ppu_context* ctx) { restore(); func_0019E384_lifted(ctx); }
