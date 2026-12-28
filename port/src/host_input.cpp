/* Controllers through SDL3 (Xbox, PlayStation, Nintendo, 8BitDo, Steam and every other pad SDL or its community list knows,
 * plugged in or taken away at any time), XInput when SDL3.dll is missing, and the keyboard and mouse. One thread reads them
 * 250 times a second and keeps the state of the one touched last. */
#include "lair.h"
#include "settings.h"
#include "ui.h"
#include "host_input.h"
#include "rsx_host_mouse.h"
#include <windows.h>
#include <xinput.h>
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SRWLOCK s_lock = SRWLOCK_INIT;
static HostPad s_pad;                       /* under s_lock */
static LONG s_rumble = 0;                   /* low motor in the high half, high motor in the low half */
struct Pulse { float low, high; uint64_t at, end; };
static Pulse s_pulse[4];                    /* under s_lock */

struct Raw { uint32_t b; float lx, ly, rx, ry, lt, rt; int kind; uint32_t ui, phys; };

static float axis(int v) { const float f = v / 32767.0f; return f < -1 ? -1 : f; }
static bool touched(const Raw& r)
{ return r.b || fabsf(r.lx) > .3f || fabsf(r.ly) > .3f || fabsf(r.rx) > .3f || fabsf(r.ry) > .3f || r.lt > .2f || r.rt > .2f; }

/* A stick at rest never sits exactly at its centre: a round dead zone, scaled so that its edge reads 0 and a full push 1.
 * Then the response curve: small movements are finer, the end of the travel is unchanged. */
static void shape(float& x, float& y, int dead_pct, int curve_pct)
{
    const float dz = dead_pct / 100.0f, m = sqrtf(x * x + y * y);
    if (m <= dz || m < 1e-4f) { x = y = 0; return; }
    float o = (m - dz) / (0.98f - dz); if (o > 1) o = 1;
    o = powf(o, 1.0f + curve_pct / 100.0f);
    x *= o / m; y *= o / m;
}

/* --- SDL3 ---------------------------------------------------------------------- */
static SDL_Gamepad* s_open[8];
static SDL_JoystickID s_ids[8];

static bool sdl_start(void)
{
    wchar_t p[1024] = L""; const DWORD len = GetModuleFileNameW(NULL, p, 1024); wchar_t* s = len && len < 1014 ? wcsrchr(p, L'\\') : nullptr; if (s) wcscpy(s + 1, L"SDL3.dll");
    if ((!s || !LoadLibraryW(p)) && !LoadLibraryW(L"SDL3.dll")) { fprintf(stderr, "[input] SDL3.dll is missing: XInput controllers only\n"); return false; }
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");      /* the focus is checked here */
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3_SIXAXIS_DRIVER, "1");
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) { fprintf(stderr, "[input] SDL: %s\n", SDL_GetError()); return false; }
    SDL_SetJoystickEventsEnabled(false); SDL_SetGamepadEventsEnabled(false);
    if (const char* base = SDL_GetBasePath()) {
        char f[1024]; snprintf(f, sizeof f, "%sgamecontrollerdb.txt", base);
        const int n = SDL_AddGamepadMappingsFromFile(f); if (n > 0) fprintf(stderr, "[input] %d controller mappings from gamecontrollerdb.txt\n", n);
    }
    return true;
}

static int sdl_kind(SDL_Gamepad* g)
{
    switch (SDL_GetGamepadType(g)) {
    case SDL_GAMEPAD_TYPE_XBOX360: case SDL_GAMEPAD_TYPE_XBOXONE: return HK_XBOX;
    case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5: return HK_PLAYSTATION;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return HK_NINTENDO;
    default: return HK_OTHER;
    }
}

static void sdl_hotplug(void)
{
    int n = 0; SDL_JoystickID* ids = SDL_GetGamepads(&n);
    for (int i = 0; i < 8; i++)
        if (s_open[i] && !SDL_GamepadConnected(s_open[i])) { fprintf(stderr, "[input] controller %d removed\n", i + 1); SDL_CloseGamepad(s_open[i]); s_open[i] = NULL; s_ids[i] = 0; }
    for (int k = 0; ids && k < n; k++) {
        int slot = -1; bool known = false;
        for (int i = 0; i < 8; i++) { if (s_open[i] && s_ids[i] == ids[k]) known = true; else if (!s_open[i] && slot < 0) slot = i; }
        if (known || slot < 0) continue;
        SDL_Gamepad* g = SDL_OpenGamepad(ids[k]); if (!g) continue;
        s_open[slot] = g; s_ids[slot] = ids[k];
        SDL_RumbleGamepad(g, 0, 0, 0);
        fprintf(stderr, "[input] controller %d: %s [%04x:%04x]\n", slot + 1, SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "?", SDL_GetGamepadVendor(g), SDL_GetGamepadProduct(g));
    }
    SDL_free(ids);
}

static Raw sdl_read(SDL_Gamepad* g)
{
    static const struct { SDL_GamepadButton s; uint32_t h; } k[] = {
        { SDL_GAMEPAD_BUTTON_SOUTH, H_A }, { SDL_GAMEPAD_BUTTON_EAST, H_B }, { SDL_GAMEPAD_BUTTON_WEST, H_X }, { SDL_GAMEPAD_BUTTON_NORTH, H_Y },
        { SDL_GAMEPAD_BUTTON_BACK, H_VIEW }, { SDL_GAMEPAD_BUTTON_TOUCHPAD, H_VIEW }, { SDL_GAMEPAD_BUTTON_START, H_MENU },
        { SDL_GAMEPAD_BUTTON_LEFT_STICK, H_L3 }, { SDL_GAMEPAD_BUTTON_RIGHT_STICK, H_R3 },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, H_LB }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, H_RB },
        { SDL_GAMEPAD_BUTTON_DPAD_UP, H_UP }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, H_DOWN }, { SDL_GAMEPAD_BUTTON_DPAD_LEFT, H_LEFT }, { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, H_RIGHT } };
    Raw r = {};
    for (const auto& e : k) if (SDL_GetGamepadButton(g, e.s)) r.b |= e.h;
    r.lx = axis(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX)); r.ly = axis(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY));
    r.rx = axis(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX)); r.ry = axis(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY));
    r.lt = axis(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)); r.rt = axis(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
    r.kind = sdl_kind(g);
    return r;
}

/* --- XInput, only without SDL3.dll ----------------------------------------------- */
typedef DWORD (WINAPI* XGet)(DWORD, XINPUT_STATE*);
typedef DWORD (WINAPI* XSet)(DWORD, XINPUT_VIBRATION*);
static XGet s_xget; static XSet s_xset;

static bool xinput_read(int port, Raw* r)
{
    XINPUT_STATE s = {}; if (!s_xget || s_xget(port, &s)) return false;
    static const struct { WORD x; uint32_t h; } k[] = { { XINPUT_GAMEPAD_A, H_A }, { XINPUT_GAMEPAD_B, H_B }, { XINPUT_GAMEPAD_X, H_X }, { XINPUT_GAMEPAD_Y, H_Y },
        { XINPUT_GAMEPAD_BACK, H_VIEW }, { XINPUT_GAMEPAD_START, H_MENU }, { XINPUT_GAMEPAD_LEFT_THUMB, H_L3 }, { XINPUT_GAMEPAD_RIGHT_THUMB, H_R3 },
        { XINPUT_GAMEPAD_LEFT_SHOULDER, H_LB }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, H_RB }, { XINPUT_GAMEPAD_DPAD_UP, H_UP }, { XINPUT_GAMEPAD_DPAD_DOWN, H_DOWN },
        { XINPUT_GAMEPAD_DPAD_LEFT, H_LEFT }, { XINPUT_GAMEPAD_DPAD_RIGHT, H_RIGHT } };
    *r = {}; r->kind = HK_XBOX;
    for (const auto& e : k) if (s.Gamepad.wButtons & e.x) r->b |= e.h;
    r->lx = axis(s.Gamepad.sThumbLX); r->ly = -axis(s.Gamepad.sThumbLY); r->rx = axis(s.Gamepad.sThumbRX); r->ry = -axis(s.Gamepad.sThumbRY);
    r->lt = s.Gamepad.bLeftTrigger / 255.0f; r->rt = s.Gamepad.bRightTrigger / 255.0f;
    return true;
}

/* --- vibration --------------------------------------------------------------------- */
static uint32_t motors(uint64_t now)        /* as s_rumble: what the pulses of this moment and the player's setting come to */
{
    const uint32_t on = (uint32_t)InterlockedCompareExchange(&s_rumble, 0, 0);
    float lo = (on >> 16) / 65535.0f, hi = (on & 0xFFFF) / 65535.0f;
    AcquireSRWLockShared(&s_lock);
    for (const auto& p : s_pulse) if (now < p.end) {
        const float t = now > p.at ? (float)(now - p.at) / (float)(p.end - p.at) : 0, k = 1 - t * t;      /* full at first, then dying away */
        lo = fmaxf(lo, p.low * k); hi = fmaxf(hi, p.high * k);
    }
    ReleaseSRWLockShared(&s_lock);
    const float k = lair_set[S_RUMBLE] * 655.35f; return (uint32_t)(lo * k) << 16 | (uint32_t)(hi * k);
}
static void motors_set(bool sdl, int pad, uint32_t v)
{
    const Uint16 lo = (Uint16)(v >> 16), hi = (Uint16)v;
    if (sdl) { if (s_open[pad]) SDL_RumbleGamepad(s_open[pad], lo, hi, v ? 1000 : 0); }
    else if (s_xset) { XINPUT_VIBRATION x = { lo, hi }; s_xset(pad, &x); }
}

/* --- keyboard and mouse ------------------------------------------------------------ */
static bool focused(void) { DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid); return pid == GetCurrentProcessId(); }

#ifdef LAIR_DEV      /* "front 1" / "front 0" in tune.txt: the window is in front, or not, whatever the desktop says */
float lair_tune(const char* name, float value);
bool lair_host_focused(void) { const int f = (int)lair_tune("front", -1); return f < 0 ? focused() : f > 0; }
#else
bool lair_host_focused(void) { return focused(); }
#endif
static bool down(int vk) { return vk > 0 && vk < 255 && (GetAsyncKeyState(vk) & 0x8000) != 0; }
static bool alt_bound(void) { for (const auto& k : lair_key) for (int v : k) if (v == VK_MENU || v == VK_LMENU || v == VK_RMENU) return true; return false; }

/* Shift beats the wings, and five taps of it are also the Windows shortcut for Sticky Keys, whose question takes the focus away
 * in the middle of a fight. The shortcut is off while our window is in front. It is a setting of the whole session, so it is
 * put back whenever we are not; nothing goes into the player's profile. Someone who uses Sticky Keys keeps them as they are. */
static STICKYKEYS s_sticky; static volatile LONG s_sticky_off, s_stopped;
static void sticky_shortcut_back(void) { if (InterlockedExchange(&s_sticky_off, 0)) SystemParametersInfoW(SPI_SETSTICKYKEYS, sizeof s_sticky, &s_sticky, 0); }
static void sticky_shortcut_off(void)
{
    STICKYKEYS k = { sizeof k };
    if (s_stopped || s_sticky_off || !SystemParametersInfoW(SPI_GETSTICKYKEYS, sizeof k, &k, 0) || (k.dwFlags & SKF_STICKYKEYSON)) return;
    if (!(k.dwFlags & SKF_HOTKEYACTIVE)) {
        /* Off already: the player wants it so, or an earlier game was killed before it could put it back. The profile knows. */
        wchar_t v[16]; DWORD n = sizeof v;
        if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Accessibility\\StickyKeys", L"Flags", RRF_RT_REG_SZ, NULL, v, &n)) return;
        const DWORD own = wcstoul(v, NULL, 10); if (!(own & SKF_HOTKEYACTIVE)) return;
        k.dwFlags |= own & (SKF_HOTKEYACTIVE | SKF_CONFIRMHOTKEY);
    }
    s_sticky = k; k.dwFlags &= ~(DWORD)(SKF_HOTKEYACTIVE | SKF_CONFIRMHOTKEY);
    if (SystemParametersInfoW(SPI_SETSTICKYKEYS, sizeof k, &k, 0)) InterlockedExchange(&s_sticky_off, 1);
    if (s_stopped) sticky_shortcut_back();                                       /* the game ended in the middle of this */
}
void lair_host_input_stop(void) { InterlockedExchange(&s_stopped, 1); sticky_shortcut_back(); }

static Raw keys_read(void)
{
    static const struct { int vk, u; } menu[] = {
        { VK_UP, U_UP }, { 'W', U_UP }, { VK_DOWN, U_DOWN }, { 'S', U_DOWN }, { VK_LEFT, U_LEFT }, { 'A', U_LEFT }, { VK_RIGHT, U_RIGHT }, { 'D', U_RIGHT },
        { VK_RETURN, U_OK }, { VK_SPACE, U_OK }, { VK_ESCAPE, U_BACK }, { VK_BACK, U_BACK }, { VK_DELETE, U_RESET }, { 'R', U_RESET },
        { 'Q', U_PREV }, { VK_PRIOR, U_PREV }, { 'E', U_NEXT }, { VK_NEXT, U_NEXT }, { VK_F1, U_TOGGLE } };
    Raw r = {}; r.kind = HK_KEYBOARD;
    for (const auto& e : menu) if (down(e.vk)) r.ui |= 1u << e.u;
    auto on = [](int f) { return down(lair_key[f][0]) || down(lair_key[f][1]); };
    for (int i = 0; i < B_PAD; i++) if (on(i)) r.b |= 1u << i;
    if (down(VK_F1)) r.b |= H_F1;
    /* Esc: the pause menu, or one step back in a menu. Which one is settled when the key goes down: the game may pause or go
     * on while it is still held, and the other button would then count as a new press. */
    static uint32_t esc; if (!down(VK_ESCAPE)) esc = 0; else if (!esc) esc = lair_in_play() ? H_MENU : H_B;
    r.b |= esc;
    if (down(VK_MENU) && !alt_bound()) { r.b = r.ui = 0; return r; }              /* Alt+Tab and the like are for Windows */
    r.lx = (float)(on(B_RIGHT) - on(B_LEFT)); r.ly = (float)(on(B_BACKWARD) - on(B_FORWARD));
    if (r.lx && r.ly) { r.lx *= .7071f; r.ly *= .7071f; }
    r.lt = r.b & H_LT ? 1.0f : 0.0f; r.rt = r.b & H_RT ? 1.0f : 0.0f;
    return r;
}

/* The player's own order of the buttons, and what the same buttons mean in a menu. */
static void pad_finish(Raw* r)
{
    if (r->lt > .35f) r->b |= H_LT; if (r->rt > .35f) r->b |= H_RT;
    const uint32_t b = r->phys = r->b;
    const struct { bool on; int u; } menu[] = {
        { (b & H_UP) || r->ly < -.55f, U_UP }, { (b & H_DOWN) || r->ly > .55f, U_DOWN }, { (b & H_LEFT) || r->lx < -.55f, U_LEFT }, { (b & H_RIGHT) || r->lx > .55f, U_RIGHT },
        { (b & H_A) != 0, U_OK }, { (b & (H_B | H_MENU)) != 0, U_BACK }, { (b & H_X) != 0, U_RESET }, { (b & H_LB) != 0, U_PREV }, { (b & H_RB) != 0, U_NEXT },
        { (b & (H_L3 | H_R3)) == (H_L3 | H_R3) || (b & H_F1), U_TOGGLE } };
    for (const auto& e : menu) if (e.on) r->ui |= 1u << e.u;
    uint32_t m = b & ~0xFFFFu; bool same = true;
    for (int i = 0; i < B_PAD; i++) { if (b >> (lair_pad[i] & 15) & 1) m |= 1u << i; same &= lair_pad[i] == i; }
    if (same) return;
    const float t[2] = { r->lt, r->rt };
    auto analog = [&](int f) { const int p = lair_pad[f] & 15; return p == 14 ? t[0] : p == 15 ? t[1] : (b >> p & 1) ? 1.0f : 0.0f; };
    r->lt = analog(14); r->rt = analog(15); r->b = m;
}

/* --- choosing a new button ----------------------------------------------------------- */
static volatile LONG s_capture = -1;         /* -1 off, -2 waiting for everything to be let go, -3 waiting for a press, >= 0 the answer */
void lair_host_capture(bool on) { InterlockedExchange(&s_capture, on ? -2 : -1); }
int  lair_host_captured(void) { const LONG v = s_capture; return v >= 0 ? (int)v : -1; }

static void capture_step(uint32_t pad)
{
    if (s_capture != -2 && s_capture != -3) return;
    int key = 0; for (int vk = 1; vk < 255 && !key; vk++)
        if (vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU && down(vk)) key = vk;
    if (s_capture == -2) { if (!key && !(pad & 0xFFFF)) InterlockedExchange(&s_capture, -3); return; }
    for (int i = 0; i < B_PAD; i++) if (pad >> i & 1) { InterlockedExchange(&s_capture, i); return; }
    if (key) InterlockedExchange(&s_capture, 0x100 + key);
}

/* --- the developer's scripted device ------------------------------------------------- */
#ifdef LAIR_DEV
/* One line: buttons(hex) lx ly rx ry lt rt hold_ms ;     hold_ms 0 = until the file changes.
 * After the ";": K vx vy = as from a keyboard, with a mouse moving that many counts a second. */
static float s_script_mx, s_script_my;
static bool script_read(Raw* r)
{
    static const char* path = getenv("LAIR_HOST_FILE");
    static uint64_t next = 0, until = 0; static FILETIME seen = {}; static Raw cur = {}; static bool on = false;
    if (!path) return false;
    const uint64_t now = GetTickCount64();
    if (now >= next) {
        next = now + 8;
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (GetFileAttributesExA(path, GetFileExInfoStandard, &a) && CompareFileTime(&a.ftLastWriteTime, &seen)) {
            FILE* f = fopen(path, "rb"); char b[160] = "";
            if (f) { fgets(b, sizeof b, f); fclose(f); }
            unsigned m = 0, hold = 0; Raw n = {}; n.kind = HK_XBOX;
            if (strchr(b, ';') && sscanf(b, "%x %f %f %f %f %f %f %u", &m, &n.lx, &n.ly, &n.rx, &n.ry, &n.lt, &n.rt, &hold) == 8) {
                float vx = 0, vy = 0; if (const char* k = strstr(b, "; K")) { n.kind = HK_KEYBOARD; sscanf(k + 3, "%f %f", &vx, &vy); } s_script_mx = vx; s_script_my = vy;
                n.b = m; cur = n; on = true; until = hold ? now + hold : 0; seen = a.ftLastWriteTime;
            }
        }
    }
    if (on && until && now >= until) { cur.b = 0; cur.lt = cur.rt = 0; until = 0; }      /* the buttons let go, the sticks stay */
    *r = cur; return on;
}
#endif

/* Under CPU contention a delayed job can hold up the whole frame, including
 * the synthesizer. Follow focus on the input thread so a paused game gives
 * the desktop its usual share again. Respect a launcher or user override. */
static void foreground_priority(bool front)
{
    static bool raised;
    static bool enabled = [] { const char* e = getenv("LAIR_FOREGROUND_BOOST"); return !e || e[0] != '0'; }();
    if (!enabled || raised == front) return;
    HANDLE process = GetCurrentProcess();
    if (GetPriorityClass(process) != (raised ? ABOVE_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS) ||
        !SetPriorityClass(process, front ? ABOVE_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS)) {
        enabled = false;
        return;
    }
    raised = front;
}

/* --------------------------------------------------------------------------------------- */
static DWORD WINAPI input_thread(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"input");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const char* no = getenv("LAIR_HOST_INPUT"); const bool devices = !(no && *no == '0');
    const bool sdl = devices && sdl_start();
    if (devices && !sdl) {
        HMODULE x = LoadLibraryW(L"xinput1_4.dll"); if (!x) x = LoadLibraryW(L"xinput9_1_0.dll");
        if (x) { s_xget = (XGet)GetProcAddress(x, "XInputGetState"); s_xset = (XSet)GetProcAddress(x, "XInputSetState"); }
    }
    int kind = HK_XBOX, active = 0, shaking = 0; uint64_t plug = 0, renew = 0, step = 0; uint32_t before = 0, ui_before = 0, sent = 0;
    bool menu_input = false, was_front = false, had = false, lost = false;       /* had: the active pad was there; lost: it went, and nothing was touched since */
    for (;; Sleep(2)) {
        const uint64_t now = GetTickCount64();
        const bool capturing = InterlockedCompareExchange(&s_capture, 0, 0) != -1;
        Raw now_r = {}; now_r.kind = kind;
        const bool front = devices && focused();
        foreground_priority(devices ? front : lair_host_focused());
        if (front != was_front) { was_front = front; if (front) sticky_shortcut_off(); else sticky_shortcut_back(); }
        if (front || (sdl && now >= plug)) {
            if (sdl) {
                SDL_UpdateGamepads();
                if (now >= plug) { plug = now + 500; sdl_hotplug(); }
            }
            Raw pads[8]; bool on[8] = {};
            for (int i = 0; i < 8; i++) { if (sdl) { on[i] = s_open[i] && SDL_GamepadConnected(s_open[i]); if (on[i]) pads[i] = sdl_read(s_open[i]); } else on[i] = i < 4 && xinput_read(i, &pads[i]); }
            const bool gone = had && !on[active] && kind != HK_KEYBOARD;
            if (!on[active]) for (int i = 0; i < 8; i++) if (on[i]) { active = i; break; }
            for (int i = 0; i < 8; i++) if (on[i] && i != active && touched(pads[i]) && !touched(pads[active])) active = i;
            had = on[active]; if (gone) lost = true; else if (had && touched(pads[active])) lost = false;
            if (front) {
                const Raw k = keys_read();
                int dx = 0, dy = 0; rsx_host_mouse_take_motion(&dx, &dy);
                const bool pad_used = on[active] && touched(pads[active]), key_used = touched(k) || k.ui || dx || dy;
                if (pad_used) kind = pads[active].kind; else if (key_used) kind = HK_KEYBOARD;
                if (!gone && (touched(k) || k.ui)) lost = false;
                if (on[active]) now_r = pads[active];
                pad_finish(&now_r); capture_step(now_r.phys);
                now_r.b |= k.b; now_r.ui |= k.ui; if (k.lx || k.ly) { now_r.lx = k.lx; now_r.ly = k.ly; }
                if (k.lt) now_r.lt = 1; if (k.rt) now_r.rt = 1;
                AcquireSRWLockExclusive(&s_lock); s_pad.mx += dx; s_pad.my += dy; ReleaseSRWLockExclusive(&s_lock);
            }
        }
#ifdef LAIR_DEV
        Raw sc; if (script_read(&sc)) { pad_finish(&sc); if (!front) capture_step(sc.phys); now_r = sc; kind = sc.kind;
            static LARGE_INTEGER last, f; LARGE_INTEGER q; QueryPerformanceCounter(&q); if (!f.QuadPart) { QueryPerformanceFrequency(&f); last = q; }
            const float dt = (float)((double)(q.QuadPart - last.QuadPart) / (double)f.QuadPart); last = q;
            AcquireSRWLockExclusive(&s_lock); s_pad.mx += s_script_mx * dt; s_pad.my += s_script_my * dt; ReleaseSRWLockExclusive(&s_lock); }
#endif
        shape(now_r.lx, now_r.ly, lair_set[S_DEADZONE], lair_set[S_CURVE]);
        shape(now_r.rx, now_r.ry, lair_set[S_DEADZONE], lair_set[S_CURVE]);
        if (now_r.lt < .06f) now_r.lt = 0; if (now_r.rt < .06f) now_r.rt = 0;
        /* A paused context may not read the pad at all until the menu closes.
         * Don't queue menu presses for it to replay on the first resumed frame. */
        const uint32_t ui_went = capturing ? 0 : now_r.ui & ~ui_before; ui_before = now_r.ui;      /* the press that answers "Press..." is no menu command */
        const uint32_t ui = now_r.ui;
        menu_input = lair_ui_open || (ui & (1u << U_TOGGLE)) || (menu_input && (ui || touched(now_r)));
        if (menu_input) now_r = {};
        const uint32_t went = now_r.b & ~before; before = now_r.b;
        AcquireSRWLockExclusive(&s_lock);
        s_pad.held = now_r.b; s_pad.lx = now_r.lx; s_pad.ly = now_r.ly; s_pad.rx = now_r.rx; s_pad.ry = now_r.ry; s_pad.lt = now_r.lt; s_pad.rt = now_r.rt; s_pad.kind = kind;
        s_pad.ui = ui; s_pad.menu_input = menu_input;
        if (menu_input) s_pad.mx = s_pad.my = 0;
        for (int i = 0; i < H_BITS; i++) if (went >> i & 1) s_pad.presses[i]++;
        for (int i = 0; i < U_COUNT; i++) if (ui_went >> i & 1) s_pad.ui_presses[i]++;
        ReleaseSRWLockExclusive(&s_lock);

        lair_ui_background(lost);
        if (shaking != active) { if (sent) motors_set(sdl, shaking, 0); shaking = active; sent = 0; }
        const uint32_t want = front && kind != HK_KEYBOARD && !lair_ui_open && lair_in_play() ? motors(now) : 0;
        /* A fading pulse changes all the time: at most some thirty messages a second, more would clog a Bluetooth pad. */
        if (want != sent ? !want || now >= step : want && now >= renew) { motors_set(sdl, active, want); sent = want; step = now + 30; renew = now + 400; }
    }
}

void lair_host_rumble(int small_on, int large) { InterlockedExchange(&s_rumble, (LONG)((uint32_t)(large * 257) << 16 | (small_on ? 0xA000u : 0u))); }

void lair_host_rumble_pulse(float low, float high, int ms)
{
    if (ms <= 0) return;
    auto unit = [](float v) { return v > 0 ? v < 1 ? v : 1 : 0; };
    const uint64_t now = GetTickCount64();
    AcquireSRWLockExclusive(&s_lock);
    Pulse* p = s_pulse; for (auto& e : s_pulse) if (e.end < p->end) p = &e;
    *p = { unit(low), unit(high), now, now + ms };
    ReleaseSRWLockExclusive(&s_lock);
}

void lair_host_mouse(float* dx, float* dy)
{
    int x = 0, y = 0; if (focused()) rsx_host_mouse_take_motion(&x, &y);
    AcquireSRWLockExclusive(&s_lock); *dx = s_pad.mx + x; *dy = s_pad.my + y; s_pad.mx = s_pad.my = 0; ReleaseSRWLockExclusive(&s_lock);
}

void lair_host_pad(HostPad* out)
{
    AcquireSRWLockExclusive(&s_lock);
    *out = s_pad; s_pad.mx = s_pad.my = 0;
    ReleaseSRWLockExclusive(&s_lock);
}

void lair_host_pad_peek(HostPad* out) { AcquireSRWLockExclusive(&s_lock); *out = s_pad; ReleaseSRWLockExclusive(&s_lock); }

void lair_host_input_start(void) { atexit(lair_host_input_stop); CreateThread(NULL, 0, input_thread, NULL, 0, NULL); }
