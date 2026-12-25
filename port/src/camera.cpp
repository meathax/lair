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
struct V3 { float x, y, z; };
static V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static float len(V3 a) { return sqrtf(dot(a, a)); }
static V3 g_v3(uint32_t ea) { return { g_rf(ea), g_rf(ea + 4), g_rf(ea + 8) }; }
static void g_put(uint32_t ea, V3 v) { g_wf(ea, v.x); g_wf(ea + 4, v.y); g_wf(ea + 8, v.z); }
static float wrap(float a) { while (a > PI) a -= 2 * PI; while (a < -PI) a += 2 * PI; return a; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* A value that follows another like a critically damped spring; time = roughly how long it takes. */
struct Follow {
    float v = 0, speed = 0;
    void to(float goal, float time, float dt, bool angle = false)
    {
        if (time < .001f) { v = goal; speed = 0; return; }
        const float w = 2 / time, x = w * dt, e = 1 / (1 + x + .48f * x * x + .235f * x * x * x);
        const float d = angle ? wrap(v - goal) : v - goal, t = (speed + w * d) * dt;
        speed = (speed - w * t) * e; v = goal + (d + t) * e; if (angle) v = wrap(v);
    }
    void set(float x) { v = x; speed = 0; }
};

static struct {
    uint32_t ctl; ULONGLONG seen, drawn; float dt;
    uint32_t cam; uint8_t kept[0x60]; float kept_fov;                  /* the game's own values while ours are in their place */
    bool on; Follow yaw, pitch, roll, dist, high, reach, share, fov, look_y, look_p, turn_y, turn_p, body[3]; float was_y, was_p, rate_y, rate_p, idle; V3 at, eye, see;
    bool lock; Follow lock_y, lock_p; float lock_for, flick_x, flick_y;
} s;
static struct { bool on; float y, p, dy, dp; ULONGLONG at; } s_aim;           /* mouse flight: where the player looks, absolute */
static volatile LONG s_recentre;

uint32_t lair_flight_controller(void) { return s.ctl && GetTickCount64() - s.seen < 2000 ? s.ctl : 0; }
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
    s.ctl = c; s.seen = GetTickCount64();
}

/* Mouse flight: the dragon turns towards the view, harder the further off it is. Keys (or a stick) win. */
bool lair_camera_steers(void) { return s_aim.on && GetTickCount64() - s_aim.at < 200; }
static float s_tail, s_brake; static ULONGLONG s_brake_at;
float lair_camera_brake(void) { return GetTickCount64() - s_brake_at < 100 ? s_brake : 0; }
bool lair_camera_steer(float* turn, float* pitch)
{
    if (!lair_set[S_CONTROLS]) { s_aim.on = false; s.lock_for = 0; return false; }
    HostPad h; lair_host_pad_peek(&h);
    const uint32_t state = s.ctl ? g_r32(s.ctl + 0x574) : 99;
    const bool keys = fabsf(*turn) > .05f || fabsf(*pitch) > .05f;
    /* Locked on and the stick left alone: the dragon turns towards the target. Close by it flies straight on, past it, and
     * comes round again; it does not dive into the ground after a target there. */
    float t[3];
    if (lair_lock_target(t) && !lair_ui_open && (lair_set[S_LOCK_VIEW] || !lair_set[S_CAMERA])) {               /* a flick: the next target that way */
        static bool out; const float push = sqrtf(h.rx * h.rx + h.ry * h.ry);
        if (push > .65f && !out) { out = true; lair_lock_flick(h.rx, h.ry * -1); } else if (push < .3f) out = false;
    }
    if (lair_set[S_LOCK_STEER] && lair_flight_controller() && (state == 0 || state == 3 || state == 6) && lair_lock_target(t)) {
        s_aim.on = false; if (keys || !s.ctl) { s.lock_for = 0; return false; }
        const V3 d = V3{ t[0], t[1], t[2] } - g_v3(g_r32(s.ctl + 0x80) + 0x30); const float n = len(d) + .01f, ease = clampf(s.lock_for * 2, 0, 1), yaw = g_rf(s.ctl + 0x94), nose = g_rf(s.ctl + 0x90); s.lock_for += s.dt;
        /* Within its own turning circle it could only fly rings around the target: it goes on until there is room to come back. */
        const float off = wrap(atan2f(d.x, d.z) - yaw), speed = g_rf(s.ctl + 0xE0); const bool beside = fabsf(off) > .9f && n < speed * TUNE("lockroom", 2.2f);
        s_tail = beside ? s_tail + s.dt : 0;                                                       /* one that stays on the tail: brake, turn on it, let it fly by */
        if (s_tail > TUNE("tailwait", .7f) && h.rt < .1f) {
            if (speed > TUNE("tailspeed", 60)) { s_brake = clampf((s_tail - .7f) * 3, 0, 1); s_brake_at = GetTickCount64(); }
            *turn = off > 0 ? -ease : ease; *pitch = clampf(nose * 1.5f, -.5f, .5f); return true;
        }
        if (n < TUNE("locknear", 45) || beside) { *pitch = clampf(nose * 1.5f, -.5f, .5f); return true; }
        float gp = -asinf(clampf(d.y / n, -1, 1)); if (gp > 0) gp *= clampf((n - 100) / 100, 0, 1);
        const float k = TUNE("lockk", 1.8f); *turn = clampf(-off * k, -1, 1) * ease; *pitch = clampf(-(gp - nose) * k, -.8f, .8f) * ease;
        return true;
    }
    if (!lair_set[S_MOUSE_STEER] || h.kind != HK_KEYBOARD || !lair_camera_free() || (h.held & H_R3) || keys || (state != 0 && state != 3 && state != 6)) { s_aim.on = false; return false; }
    if (!s_aim.on) { if (!s_aim.dy && !s_aim.dp) return false; s_aim.on = true; }              /* begins with the first move of the mouse */
    s_aim.at = GetTickCount64();
    const float k = TUNE("aimk", 3.2f), dy = wrap(s_aim.y - s.was_y), dp = s_aim.p - s.was_p;
    *turn = clampf(-dy * k, -1, 1); *pitch = clampf(-dp * k, -1, 1);
    return true;
}

static void restore(void) { if (s.cam) { memcpy(vm_base + s.cam + 0x160, s.kept, sizeof s.kept); g_wf(s.cam + 0x148, s.kept_fov); s.cam = 0; } }

/* func_002189FC(HUD's arrow): it points to the nearest objective, which is kept at +0x50 (0 = there is none). */
static struct { V3 at; ULONGLONG seen; } s_objective;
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
    if (node) { s_objective.at = g_v3(node + 0xA0); s_objective.seen = GetTickCount64(); }
}

/* The arrow is only worked out while it shows. Asked for with the button, the nearest objective is looked up in the same
 * list: func_002DB778(objectives, player, array, 2), an array of pointers that belongs to the caller. */
void func_002DB778(ppu_context*); void func_0044C1FC(ppu_context*);
static void find_objective(const ppu_context* ctx)
{
    static ULONGLONG asked; const ULONGLONG now = GetTickCount64(); if (now - asked < 250) return; asked = now;
    const uint32_t manager = g_r32(g_r32(0xB529AC - 0x7FE0)); if (!manager) return;
    GuestCall c(ctx); const uint32_t array = (uint32_t)c.gpr[1] - 0x100; c.gpr[1] -= 0x400;
    g_w32(array, 0); g_w32(array + 4, 0); g_w32(array + 8, 0); g_w32(array + 12, 0x10);
    c.gpr[3] = manager; c.gpr[4] = 0; c.gpr[5] = array; c.gpr[6] = 2; func_002DB778(&c);
    const uint32_t list = g_r32(array), n = g_r32(array + 4); float best = 1e30f;
    for (uint32_t i = 0; i < n && i < 64; i++) {
        const uint32_t o = g_r32(list + i * 4), node = o ? g_r32(o + 8) : 0; if (!node) continue;
        const V3 at = g_v3(node + 0xA0); const float d = len(at - s.at); if (d < best) { best = d; s_objective.at = at; s_objective.seen = now; }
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
    if (lair_ui_open) h.rx = h.ry = mx = my = 0;
    const float count = lair_set[S_MOUSE_SPEED] / 100.0f * .0022f; mx *= count; my *= count;
    const float speed = lair_set[S_LOOK_SPEED] / 100.0f, inv = lair_set[S_INVERT_LOOK] ? -1.0f : 1.0f;
    const float ease = 1 - expf(-dt / TUNE("lookease", .045f));
    s.rate_y += (h.rx * speed * TUNE("looky", 3.3f) - s.rate_y) * ease;
    s.rate_p += (h.ry * speed * inv * TUNE("lookp", 2.0f) - s.rate_p) * ease;
    const float dy = -s.rate_y * dt - mx, dp = s.rate_p * dt + my * inv;
    static ULONGLONG r3; static bool was3; const bool now3 = (h.held & (H_R3 | H_L3)) == H_R3;               /* a tap of R3: back behind the dragon */
    if (now3 && !was3) r3 = GetTickCount64(); if (!now3 && was3 && GetTickCount64() - r3 < 300) s_recentre = 1; was3 = now3;
    s_aim.dy = -mx; s_aim.dp = my * inv;
    float t[3];                                                        /* locked on: the target stays in the picture, just above the dragon */
    if (lair_lock_target(t) && lair_set[S_LOCK_VIEW] && !about) {
        const V3 d = V3{ t[0], t[1], t[2] } - (s.at + V3{ 0, 5, 0 }); const float n = len(d) + .01f, near_ = TUNE("lockclose", 40);
        if (!s.lock) { s.lock = true; s.lock_y.set(wrap(s.yaw.v + s.look_y.v)); s.lock_p.set(s.pitch.v + s.look_p.v); s.flick_x = s.flick_y = 0; }
        if (n > near_) { const float tm = TUNE("lockview", .35f); s.lock_y.to(atan2f(d.x, d.z), tm, dt, true); s.lock_p.to(clampf(-asinf(clampf(d.y / n, -1, 1)) + TUNE("lockdown", .09f), -.9f, .9f), tm, dt); }
        else s.lock_y.speed = s.lock_p.speed = 0;
        s.look_y.set(wrap(s.lock_y.v - s.yaw.v)); s.look_p.set(s.lock_p.v - s.pitch.v); s.idle = 0; s_aim.y = s.lock_y.v; s_aim.p = s.lock_p.v;
        s.flick_x += mx; s.flick_y -= my; const float fade = expf(-dt / .12f); s.flick_x *= fade; s.flick_y *= fade;
        if (fabsf(s.flick_x) + fabsf(s.flick_y) > TUNE("flick", .22f)) { lair_lock_flick(s.flick_x, s.flick_y); s.flick_x = s.flick_y = 0; }
        return;
    }
    if (s.lock) { s.lock = false; s.idle = .6f; }
    if (lair_camera_steers()) {                                        /* the view is where the mouse put it, whatever the dragon does */
        s_aim.y = wrap(s.was_y + clampf(wrap(s_aim.y + dy - s.was_y), -1.4f, 1.4f)); s_aim.p = clampf(s_aim.p + dp, -1.2f, 1.2f);
        s.look_y.set(wrap(s_aim.y - s.yaw.v)); s.look_p.set(s_aim.p - s.pitch.v); s.idle = 0; return;
    }
    const bool used = fabsf(h.rx) + fabsf(h.ry) > .02f || mx || my;
    s.idle = used ? 0 : s.idle + dt; if (!lair_set[S_LOOK_BACK] && s.idle < 50) s.idle = 0;
    s.look_y.v = about ? s.look_y.v + dy : wrap(s.look_y.v + dy); s.look_p.v = clampf(s.look_p.v + dp, -1.2f, 1.2f);
    if (InterlockedExchange(&s_recentre, 0)) s.idle = 100;
    if (now3 && !used && GetTickCount64() - r3 > 300) {                /* held: over to the objective. The game itself just looks back, which stays for when there is none */
        find_objective(ctx);
        if (GetTickCount64() - s_objective.seen < 1000) { const V3 d = s_objective.at - (s.at + V3{ 0, 5, 0 }); goal = d * (1 / (len(d) + .01f)); goal.y -= TUNE("goaldown", .09f); }
        const float t = TUNE("goaltime", .35f), gy = wrap(atan2f(goal.x, goal.z) - s.yaw.v), gp = clampf(-asinf(clampf(goal.y, -1, 1)) - s.pitch.v, -1.2f, 1.2f);
        s.look_y.to(gy, t, dt, true); s.look_p.to(gp, t, dt); s.idle = 60; return;
    }
    if (about && !used) { s.look_y.to(PI, TUNE("about", .9f), dt); s.idle = 60; return; }
    const float wait = TUNE("backwait", 1.1f);
    if (s.idle > wait) { const float t = s.idle > 50 ? .25f : TUNE("backtime", .8f); s.look_y.to(0, t, dt, true); s.look_p.to(0, t, dt, true); }
    else s.look_y.speed = s.look_p.speed = 0;
    s_aim.y = wrap(s.yaw.v + s.look_y.v); s_aim.p = s.pitch.v + s.look_p.v;
}

/* From the dragon outwards, the camera stops at whatever is in the way: how far it can go of the way it wants to. One
 * sweep of a small ball (func_002D0FEC); the game's own collide-and-slide loops for ever when it starts inside something. */
static V3 cross(V3 a, V3 b);
#ifdef LAIR_DEV
static V3 s_rider;
#endif
static float clear_way(ppu_context* ctx, uint32_t cam, V3 from, V3 dir, float want)
{
    const uint32_t hull = g_r32(g_r32(s.ctl + 0xF84) + 0x1478); if (!hull) return want;
    GuestCall c(ctx); const uint32_t m = (uint32_t)((c.gpr[1] - 0x300) & ~0xFull);
    memset(vm_base + m, 0, 0x100); g_put(m, from); g_put(m + 0x10, dir);
    c.gpr[1] = m - 0x100; c.gpr[3] = hull; c.gpr[4] = m; c.gpr[5] = m + 0x10; c.gpr[6] = m + 0x10; c.gpr[7] = 0; c.gpr[8] = m + 0x20; c.fpr[1] = TUNE("ball", 1.2f); c.fpr[2] = want;
    func_002D0FEC(&c);
    if (!(uint32_t)c.gpr[3]) return want;
#ifdef LAIR_DEV
    static ULONGLONG t; if (TUNE("hlog", 0) && GetTickCount64() - t > 200) { t = GetTickCount64(); printf("[hit] want %.1f from %.1f %.1f %.1f:", want, from.x, from.y, from.z);
        for (int i = 0; i < 0xD0; i += 4) { const uint32_t w = g_r32(m + 0x20 + i); if (w) printf(" +%X:%.4g/%X", i, g_rf(m + 0x20 + i), w); } printf("\n"); fflush(stdout); }
#endif
    return want * clampf(g_rf(m + 0x20 + 0x60), 0, 1);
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

static void flight(ppu_context* ctx, uint32_t cam)
{
    const uint32_t c = s.ctl, geo = g_r32(c + 0x80); const float dt = clampf(s.dt, .001f, .1f);
    V3 pos = g_v3(geo + 0x30); const V3 f = g_v3(geo + 0x20), r = g_v3(geo), u = g_v3(geo + 0x10), was = g_v3(cam + 0x190);
    const float speed = g_rf(c + 0xE0), yaw = atan2f(f.x, f.z), pitch = -asinf(clampf(f.y, -1, 1)), roll = atan2f(r.y, u.y);
    const uint32_t state = g_r32(c + 0x574); const bool hover = state == 6, about = state == 0x14;
    const float size = lair_set[S_LOOK_DIST] / 100.0f, away = (hover ? TUNE("hovdist", 25) : TUNE("near", 17) + clampf(speed / 180, 0, 1.3f) * TUNE("far", 8)) * size;
    if (!s.on || len(pos - s.at) > 60) {                              /* start from where the game's camera is */
        s.on = true; s.at = pos; s.was_y = yaw; s.was_p = pitch; s.turn_y.set(0); s.turn_p.set(0); for (Follow& b : s.body) b.set(0); s.high.set(TUNE("height", 5)); s.yaw.set(yaw); s.pitch.set(pitch); s.roll.set(0); s.dist.set(away); s.reach.set(1); s.share.set(1); s.look_y.set(0); s.look_p.set(0); s.rate_y = s.rate_p = 0; s.fov.set(g_rf(cam + 0x148));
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
    const float lag = TUNE("lag", .18f), lead = TUNE("lead", .15f);
    s.yaw.to(yaw + s.turn_y.v * lead, lag, dt, true);
    s.pitch.to(clampf((pitch + s.turn_p.v * lead) * TUNE("follow", .92f), -1.25f, 1.25f), lag, dt, true);
    look(ctx, dt, about, g_v3(g_r32(c + 0xF84) + 0x180));
    s.roll.to(roll * TUNE("lean", .14f), .3f, dt, true);
    s.dist.to(away, .7f, dt); s.high.to(hover ? TUNE("hovhigh", 8) : TUNE("height", 5), .7f, dt);
    s.fov.to(TUNE("fov", 37) + clampf((speed - 60) / 120, 0, 1) * TUNE("fovfast", 5), .6f, dt);

    const float y = s.yaw.v + s.look_y.v, cr = cosf(s.roll.v), sr = sinf(s.roll.v), hull = TUNE("hull", 1);
    const V3 right = { cosf(y), 0, -sinf(y) }; V3 fwd, up, from, way; float p, full, can;
    /* Looking up from below brings the camera to the ground: it then rises along the ground as far as it must, instead of
     * creeping into the dragon. */
    auto place = [&](float share) {
        p = clampf(s.pitch.v + s.look_p.v * share, -1.45f, 1.45f); const float cp = cosf(p);
        fwd = { sinf(y) * cp, -sinf(p), cosf(y) * cp };
        up = { fwd.y * right.z - fwd.z * right.y, fwd.z * right.x - fwd.x * right.z, fwd.x * right.y - fwd.y * right.x };
        from = pos + up * TUNE("pivot", 3.0f); way = pos + up * s.high.v - fwd * s.dist.v - from; full = len(way); way = way * (1 / full);
        return can = hull ? clear_way(ctx, cam, from, way, full) / full : 1;
    };
    float share = 1; if (s.look_p.v < -.05f) while (place(share) < .8f && share > 0) share -= .2f;
    s.share.to(share, share < s.share.v ? .1f : .4f, dt); place(clampf(s.share.v, 0, 1));
    if (can < s.reach.v) s.reach.to(can, .06f, dt); else s.reach.to(can, .6f, dt);       /* in at once, out slowly */
    const V3 at = from + way * (full * clampf(s.reach.v, .12f, 1));

    s.cam = cam; memcpy(s.kept, vm_base + cam + 0x160, sizeof s.kept); s.kept_fov = g_rf(cam + 0x148);
    g_put(cam + 0x160, right * cr + up * sr); g_put(cam + 0x170, up * cr - right * sr); g_put(cam + 0x180, fwd); g_put(cam + 0x190, at);
    g_wf(cam + 0x148, s.fov.v);
    s.drawn = GetTickCount64(); s.eye = at; s.see = fwd;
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

/* Clinging to a beast (+CCC other than 0 and 6) the dragon sits on something solid: the game's own camera shows that.
 * The game makes a new follow camera for every change of its flight mode (near enemies, in the open ...) and for a second
 * shows a blend between the two (class 10132A28); our view is the same in all of them and stays through the blend. */
static uint32_t s_follow;                                             /* the follow camera of the last picture that was ours */
static bool blending(uint32_t cam) { const uint32_t to = s.ctl ? g_r32(s.ctl + 0xF84) : 0; return to && to != s_follow && g_r32(cam) == 0x10132A28; }
static bool ours(uint32_t cam)
{
    if (!lair_set[S_CAMERA] || !TUNE("cam", 1) || !s.ctl || GetTickCount64() - s.seen > 2000) return false;
    const uint32_t grip = g_r32(s.ctl + 0xCCC); if (grip != 0 && grip != 6) return false;
    if (cam == g_r32(s.ctl + 0xF84)) { if (g_rf(cam + 0x124) != 0) return false; s_follow = cam; return true; }
    return blending(cam);
}

/* Between our camera and the game's the view glides instead of jumping. */
static struct { bool any, flying, mine; ULONGLONG at; V3 pos, eye, off, fwd, up, now_fwd, now_up; float fov, now_fov, left; } s_glide;
static V3 unit(V3 v) { const float n = len(v); return n > 1e-5f ? v * (1 / n) : v; }
static V3 cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static void glide(uint32_t cam, bool mine)
{
    auto& g = s_glide; const ULONGLONG now = GetTickCount64(); const bool flying = s.ctl && now - s.seen < 2000;
    V3 eye = g_v3(cam + 0x190), fwd = g_v3(cam + 0x180), up = g_v3(cam + 0x170); float fov = g_rf(cam + 0x148);
    if (flying) {
        const V3 pos = g_v3(g_r32(s.ctl + 0x80) + 0x30); V3 off = eye - pos;
        if (g.any && g.mine != mine && now - g.at < 1500 && (g.flying || g_r32(cam) == 0x10132A28)) {
            const V3 old = g.eye - (g.flying ? g.pos : pos); if (len(old - off) < 150) { g.left = 1; g.off = old; g.fwd = g.now_fwd; g.up = g.now_up; g.fov = g.now_fov; }
        }
        if (g.left > 0) {
            g.left -= clampf(s.dt, 0, .1f) / TUNE("glide", .6f); const float x = clampf(g.left, 0, 1), k = x * x * (3 - 2 * x);
            if (!s.cam) { s.cam = cam; memcpy(s.kept, vm_base + cam + 0x160, sizeof s.kept); s.kept_fov = fov; }
            off = off * (1 - k) + g.off * k; fwd = unit(fwd * (1 - k) + g.fwd * k); up = up * (1 - k) + g.up * k; fov = fov * (1 - k) + g.fov * k;
            const V3 left = unit(cross(up, fwd)); up = cross(fwd, left); eye = pos + off;
            g_put(cam + 0x160, left); g_put(cam + 0x170, up); g_put(cam + 0x180, fwd); g_put(cam + 0x190, eye); g_wf(cam + 0x148, fov);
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
        glide(cam, mine);
#ifdef LAIR_DEV
        static uint32_t was[4]; const uint32_t is[4] = { cam, mine, s.ctl ? g_r32(s.ctl + 0xE78) : 0, s.ctl ? g_r32(s.ctl + 0xCCC) : 0 };
        if (memcmp(was, is, sizeof is)) { if (g_r32(cam) == 0x10132A28) { printf("[blend] %08X:", cam); for (uint32_t o = 0; o < 0x1600; o += 4) { const uint32_t w = g_r32(cam + o); if (w >= 0x90000000 && w < 0x94800000 && !(w & 3)) { const uint32_t v = g_r32(w); if (v >= 0x10130000 && v < 0x10138000) printf(" +%X %08X(%08X)", o, w, v); } else if (o >= 0x100 && o < 0x160) printf(" +%X=%g", o, g_rf(cam + o)); } printf("\n"); }
            memcpy(was, is, sizeof is); printf("[view] t %llu camera %08X (%08X, follow %08X) %s, mode %X, grip %X, blend %.2f\n", GetTickCount64() % 1000000, cam, g_r32(cam), s.ctl ? g_r32(s.ctl + 0xF84) : 0, mine ? "ours" : "the game's", is[2], is[3], g_rf(cam + 0x124)); fflush(stdout); }
#endif
    }
    func_002A3D38_lifted(ctx);
}

/* func_002C25D8(cameras, dt): every camera's next step. */
void func_002C25D8(ppu_context* ctx) { restore(); if (const float slow = TUNE("slow", 0)) Sleep((DWORD)slow); s.dt = (float)ctx->fpr[1]; func_002C25D8_lifted(ctx); }

/* func_0019E384(flight controller, camera, ...): what the flight wants from the game's camera. */
void func_0019E384(ppu_context* ctx) { restore(); func_0019E384_lifted(ctx); }
