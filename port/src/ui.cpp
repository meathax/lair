/* PC SETTINGS in the game's look: its own options backdrop, highlight, arrows and slider (from the player's game files)
 * and a calligraphic Roman in small capitals (Palatino, part of Windows). Dear ImGui draws the quads and the letters. */
#include "lair.h"
#include "ui.h"
#include "ui_controls.h"
#include "settings.h"
#include "host_input.h"
#include "archive.h"
#include "glyphs.h"
#include "rsx_draw_engine.h"
#include "rsx_host_mouse.h"
#include "../misc/osk_native.h"
#include "../third_party/imgui/imgui.h"
#include "../third_party/imgui/imgui_internal.h"
#include "../third_party/imgui/backends/imgui_impl_dx12.h"
#include <windows.h>
#include <d3d12.h>
#include <math.h>
#include <stdio.h>
#include <string>
#include <vector>

/* ---- pages ---------------------------------------------------------------------------------- */

enum { ACT_BUTTONS = 1000, ACT_RESET, ACT_QUIT };
struct Page { const char* name; std::vector<int> rows; };
static const Page k_pages[] = {
    { "Display",  { S_DISPLAY, S_WINDOW, S_RESOLUTION, S_FPS, S_VSYNC, S_ASPECT, S_HDR, S_HDR_WHITE } },
    { "Graphics", { S_AA, S_SHARPNESS, S_ANISO, S_SHADOWS, S_MOTION_BLUR, S_DOF, S_BLOOM, S_FOV } },
    { "Camera",   { S_CAMERA, S_LOOK_SPEED, S_MOUSE_SPEED, S_LOOK_DIST, S_LOOK_BACK, S_LOCK_VIEW, S_SHAKE, S_INVERT_LOOK } },
    { "Flight",   { S_CONTROLS, S_TURN_SPEED, S_INVERT_FLY, S_AUTO_LEVEL, S_MOUSE_STEER, S_LOCK_MODE, S_LOCK_STEER } },
    { "Controls", { S_CONTROLS, ACT_BUTTONS, S_RUMBLE, S_DEADZONE, S_CURVE } },
    { "System",   { S_VOLUME, S_MUTE_BACK, S_PAUSE_BACK, S_SKIP_INTRO, S_SHOW_FPS, ACT_RESET, ACT_QUIT } },
};
/* Settings that only the enhanced camera or the enhanced controls have. */
static const char* needs(int id)
{
    if (lair_set[S_HDR] && id == S_SHARPNESS) return "Only in SDR.";
    const bool cam = !lair_set[S_CAMERA], ctl = !lair_set[S_CONTROLS];
    if (cam && (id == S_LOOK_SPEED || id == S_LOOK_DIST || id == S_LOOK_BACK || id == S_LOCK_VIEW || id == S_SHAKE || id == S_MOUSE_STEER)) return "Only with the Enhanced flight camera.";
    if (ctl && (id == S_TURN_SPEED || id == S_AUTO_LEVEL || id == S_MOUSE_STEER || id == S_LOCK_MODE || id == S_LOCK_STEER || id == S_SHAKE)) return "Only with the Enhanced flight controls.";
    return nullptr;
}
enum { N_PAGES = sizeof k_pages / sizeof k_pages[0] };
static const char* const k_does[B_COUNT] = {
    "Flap Wings, Run", "Claws and Tail", "Fire", "Mount, Bite, Use", "Lock On, Pick Up", "Dash; Stick Aside: Dodge", "Change Camera", "Pause",
    "Half Turn", "Centre the View; Hold: Objective", "Rage", "Dragon Vision", "Dodge Left", "Dodge Right", "Brake; with R2: Land, Take Off", "Fly Faster",
    "Dive, Walk Ahead", "Climb, Walk Back", "Turn Left", "Turn Right" };

/* ---- state ---------------------------------------------------------------------------------- */

enum Mode { M_CLOSED, M_PAGES, M_BUTTONS, M_CAPTURE, M_QUIT, M_RESET, M_TEXT };
static Mode s_mode = M_CLOSED, s_back = M_CLOSED;
static int s_page, s_row[N_PAGES], s_brow, s_bcol, s_yes;
static bool s_resume;                             /* we pressed Pause to open: press Back again when closing */
static volatile LONG s_ask;                       /* 1 PC settings from the game's menu, 2 the quit question */
static float s_fade, s_time, s_glow_y = -1;
static HostPad s_pad; static uint8_t s_seen[U_COUNT];

void lair_pc_menu(bool) { InterlockedExchange(&s_ask, 1); }
void lair_quit_question(void) { InterlockedExchange(&s_ask, 2); }

/* ---- drawing -------------------------------------------------------------------------------- */

static ImDrawList* D; static float K = 1, OX = 0, OY = 0;       /* the page is laid out on 1280 x 720, centred */
static ImFont *f_text, *f_italic;
static ImVec2 P(float x, float y) { return ImVec2(OX + x * K, OY + y * K); }
static ImU32 rgba(int r, int g, int b, float a) { return IM_COL32(r, g, b, (int)(255 * (a < 0 ? 0 : a > 1 ? 1 : a) + .5f)); }
static ImU32 cream(float a) { return rgba(245, 233, 205, a); }
static ImU32 gold(float a) { return rgba(255, 208, 84, a); }

struct Art { const char* name; ImTextureData* t; bool tried; };
enum { T_BACK, T_BACK2, T_PATTERN, T_STRIP, T_LEFT, T_RIGHT, T_CURSOR, T_METER, T_METER_FRAME, T_ART };
static Art s_art[T_ART] = { { "soundSettingsBackground" }, { "soundSettings_Background2ndLayer" }, { "menu_bgp_options.2" }, { "menu_CommonHighlightFront2.1" },
    { "menu_CommonArrowsLeft.1" }, { "menu_CommonArrowsRight.1" }, { "soundSettingsCursor" }, { "soundSettingsMeterColorSpread" }, { "soundSettingsMeterFrame" } };

static ImTextureData* upload(const std::vector<uint8_t>& px, int w, int h)
{
    ImTextureData* t = IM_NEW(ImTextureData)(); t->Create(ImTextureFormat_RGBA32, w, h); memcpy(t->Pixels, px.data(), px.size()); t->UseColors = true;
    ImGui::RegisterUserTexture(t); return t;
}
static ImTextureData* art(int i)
{
    Art& a = s_art[i];
    if (!a.tried) {
        a.tried = true; Picture p;
        if (lair_picture(a.name, &p)) {
            if (i == T_PATTERN) for (size_t k = 0; k < p.rgba.size(); k += 4) { p.rgba[k + 3] = p.rgba[k]; p.rgba[k] = p.rgba[k + 1] = p.rgba[k + 2] = 255; }
            a.t = upload(p.rgba, p.w, p.h);
        }
    }
    return a.t;
}
static ImTextureData* glyph(int g, bool key)
{
    static struct { int id; ImTextureData* t; } c[96]; static int n; const int id = g | (key ? 0x1000 : 0);
    for (int i = 0; i < n; i++) if (c[i].id == id) return c[i].t;
    if (n == 96) return NULL;
    std::vector<uint8_t> px; const int H = 128, W = key ? H : (int)(H * lair_glyph_shape(g));
    if (key) lair_key_glyph(g, W, H, &px); else lair_glyph(g, W, H, &px);
    c[n] = { id, upload(px, W, H) }; return c[n++].t;
}
static void image(ImTextureData* t, float x0, float y0, float x1, float y1, ImU32 c, float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1)
{ if (t) D->AddImage(t->GetTexRef(), P(x0, y0), P(x1, y1), ImVec2(u0, v0), ImVec2(u1, v1), c); }

/* A button picture centred on x, y; returns its width. */
static float button(int g, bool key, float x, float y, float h, float a, bool centred = true)
{
    ImTextureData* t = glyph(g, key); if (!t) return 0;
    const float w = h * t->Width / t->Height; if (!centred) x += w * .5f;
    image(t, x - w * .5f, y - h * .5f, x + w * .5f, y + h * .5f, rgba(255, 255, 255, a)); return w;
}

/* One line in small capitals; y is the middle of the capitals, x the left end, the middle or the right end (at 0, .5, 1). */
static float text(float x, float y, float size, ImU32 c, const char* t, float at = 0, bool caps = true, ImFont* f = NULL, float shadow = .75f)
{
    if (!f) f = f_text; const float s = size * K, s2 = caps ? s * .80f : s;
    ImFontBaked* b1 = f->GetFontBaked(s); const ImFontGlyph* H = b1->FindGlyph('H'); const float top = H ? H->Y0 : 0, base = H ? H->Y1 : s * .75f;
    ImFontBaked* b2 = f->GetFontBaked(s2); const ImFontGlyph* H2 = b2->FindGlyph('H'); const float base2 = H2 ? H2->Y1 : base;
    float px = 0, py = 0;
    for (int pass = 0; pass < 2; pass++) {
        float w = 0; const char* p = t;
        while (*p) {
            const bool low = caps && *p >= 'a' && *p <= 'z'; char run[96]; int n = 0;
            while (*p && n < 95 && (caps && *p >= 'a' && *p <= 'z') == low) { run[n++] = low ? (char)(*p - 32) : *p; p++; }
            run[n] = 0; const float sz = low ? s2 : s;
            if (pass) {
                const ImVec2 q(floorf(px + w), floorf(py + base - (low ? base2 : base)));
                if (shadow > 0) D->AddText(f, sz, ImVec2(q.x + 1.5f * K, q.y + 1.5f * K), rgba(0, 0, 0, shadow * (c >> 24) / 255.0f), run);
                D->AddText(f, sz, q, c, run);
            }
            w += f->CalcTextSizeA(sz, FLT_MAX, 0, run).x;
        }
        if (!pass) { const ImVec2 o = P(x, y); px = o.x - w * at; py = o.y - (top + base) * .5f; } else return w / K;
    }
    return 0;
}
static void wrapped(float x, float y, float size, float width, ImU32 c, const char* t)       /* centred lines of plain italic */
{
    std::string line, word; float yy = y; auto wide = [&](const std::string& s) { return f_italic->CalcTextSizeA(size * K, FLT_MAX, 0, s.c_str()).x / K; };
    for (const char* p = t;; p++) {
        if (*p && *p != ' ') { word += *p; continue; }
        const std::string next = line.empty() ? word : line + " " + word;
        if (wide(next) > width && !line.empty()) { text(x, yy, size, c, line.c_str(), .5f, false, f_italic); yy += size * 1.25f; line = word; } else line = next;
        word.clear(); if (!*p) break;
    }
    text(x, yy, size, c, line.c_str(), .5f, false, f_italic);
}
/* A strip that fades out at both ends. */
static void strip(ImTextureData* t, float x0, float y0, float x1, float y1, float fade, ImU32 c)
{
    const ImTextureRef ref = t ? t->GetTexRef() : D->_Data->FontAtlas->TexRef; const ImVec2 white = D->_Data->TexUvWhitePixel;
    D->PushTexture(ref); D->PrimReserve(18, 8);
    const float xs[4] = { x0, x0 + fade, x1 - fade, x1 }; const ImDrawIdx b = (ImDrawIdx)D->_VtxCurrentIdx;
    for (int i = 0; i < 3; i++) for (const int k : { 0, 1, 2, 1, 3, 2 }) D->PrimWriteIdx((ImDrawIdx)(b + i * 2 + k));
    for (int i = 0; i < 4; i++) for (int j = 0; j < 2; j++)
        D->PrimWriteVtx(P(xs[i], j ? y1 : y0), t ? ImVec2((xs[i] - x0) / (x1 - x0), (float)j) : white, i == 0 || i == 3 ? c & 0x00FFFFFF : c);
    D->PopTexture();
}
static void frame(float x0, float y0, float x1, float y1, float a)          /* the game's box: a wide and a thin line */
{
    D->AddRectFilled(P(x0, y0), P(x1, y1), rgba(20, 9, 3, .62f * a));
    D->AddRect(P(x0, y0), P(x1, y1), rgba(236, 206, 140, .55f * a), 0, 2.2f * K);
    D->AddRect(P(x0 + 6, y0 + 6), P(x1 - 6, y1 - 6), rgba(236, 206, 140, .28f * a), 0, 1.0f * K);
}

static void backdrop(float W, float H, float a)
{
    ImTextureData* t = art(T_BACK); const ImVec2 full(W, H);
    if (t) {
        const float r = (W / H) / ((float)t->Width / t->Height); const float du = r < 1 ? (1 - r) * .5f : 0, dv = r > 1 ? (1 - 1 / r) * .5f : 0;
        D->AddImage(t->GetTexRef(), ImVec2(0, 0), full, ImVec2(du, dv), ImVec2(1 - du, 1 - dv), rgba(150, 140, 130, a));
        if (ImTextureData* t2 = art(T_BACK2)) D->AddImage(t2->GetTexRef(), ImVec2(0, 0), full, ImVec2(du, dv), ImVec2(1 - du, 1 - dv), rgba(140, 130, 120, a * (.25f + .20f * sinf(s_time * .9f))));
    } else D->AddRectFilledMultiColor(ImVec2(0, 0), full, rgba(70, 30, 8, a), rgba(30, 10, 4, a), rgba(16, 6, 3, a), rgba(84, 40, 10, a));
    if (ImTextureData* pt = art(T_PATTERN)) {                                    /* the ornament, turning slowly */
        const float th = s_time * .02f, S = H * .62f, c = cosf(th) * S, s = sinf(th) * S; const ImVec2 o(W * .5f, H * .5f);
        D->PushTexture(pt->GetTexRef()); const int n = 3 + (int)(W / H);
        for (int j = -n; j < n; j++) for (int i = -n; i < n; i++) {
            const auto at = [&](float u, float v) { return ImVec2(o.x + u * c - v * s, o.y + u * s + v * c); };
            const ImVec2 q[4] = { at((float)i, (float)j), at(i + 1.f, (float)j), at(i + 1.f, j + 1.f), at((float)i, j + 1.f) };
            D->AddImageQuad(pt->GetTexRef(), q[0], q[1], q[2], q[3], ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), rgba(40, 14, 2, .20f * a));
        }
        D->PopTexture();
    }
    const ImU32 e = rgba(0, 0, 0, .72f * a), z = rgba(0, 0, 0, 0);
    D->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H * .30f), e, e, z, z); D->AddRectFilledMultiColor(ImVec2(0, H * .72f), full, z, z, e, e);
}

/* ---- navigation -------------------------------------------------------------------------------- */

struct Nav { bool u[U_COUNT]; int dx, dy; bool fast; bool mouse, moved, click, held; float mx, my; int wheel; };
static Nav s_nav; static bool s_lb_was;           /* the left mouse button was down */

static void navigate(float dt)
{
    static float hold; static int hx, hy; Nav& n = s_nav; n = {};
    lair_host_pad_peek(&s_pad);
    for (int i = 0; i < U_COUNT; i++) { n.u[i] = s_pad.ui_presses[i] != s_seen[i]; s_seen[i] = s_pad.ui_presses[i]; }
    const int x = (int)(s_pad.ui >> U_RIGHT & 1) - (int)(s_pad.ui >> U_LEFT & 1), y = (int)(s_pad.ui >> U_DOWN & 1) - (int)(s_pad.ui >> U_UP & 1);
    n.dx = (int)n.u[U_RIGHT] - (int)n.u[U_LEFT]; n.dy = (int)n.u[U_DOWN] - (int)n.u[U_UP];
    if ((x || y) && x == hx && y == hy) { hold += dt; if (hold > .42f) { hold -= .075f; n.dx = x; n.dy = y; n.fast = true; } } else hold = 0;
    hx = x; hy = y;

    static POINT last; static float shown; POINT p; GetCursorPos(&p); HWND own = GetForegroundWindow(); RECT rc = {};
    char cls[32] = "";
    const bool front = lair_host_focused() && own && GetClassNameA(own, cls, sizeof cls) && !strcmp(cls, "ps3recomp_d3d12_engine");
    n.moved = front && (p.x != last.x || p.y != last.y);
    if (n.moved) shown = 3; else shown = fmaxf(0.f, shown - dt);
    last = p; if (front) { ScreenToClient(own, &p); GetClientRect(own, &rc); }
    const bool lb = front && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    if (lb) shown = 3;
    n.mouse = front && shown > 0 && PtInRect(&rc, p); n.held = lb && n.mouse; n.click = n.held && !s_lb_was; s_lb_was = lb;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    if (rc.right > 0 && rc.bottom > 0) { n.mx = (p.x * ds.x / rc.right - OX) / K; n.my = (p.y * ds.y / rc.bottom - OY) / K; }
    n.wheel = front ? rsx_host_mouse_take_wheel() : (rsx_host_mouse_take_wheel(), 0);
    if (n.wheel) shown = 3;
    rsx_host_mouse_hide(!n.mouse);
}
static bool over(float x0, float y0, float x1, float y1) { return s_nav.mouse && s_nav.mx >= x0 && s_nav.mx < x1 && s_nav.my >= y0 && s_nav.my < y1; }

static void go(Mode m) { s_mode = m; s_glow_y = -1; InterlockedExchange(&lair_ui_open, m != M_CLOSED); }
static void close_menu(void) { go(M_CLOSED); if (s_resume) { s_resume = false; lair_press(PS_CIRCLE, 120); } }

/* ---- the pages ---------------------------------------------------------------------------------- */

static void glow(float x0, float x1, float y, float h, float a, float dt)
{
    if (s_glow_y < 0) s_glow_y = y; s_glow_y += (y - s_glow_y) * (1 - expf(-dt * 22));
    const float p = .82f + .18f * sinf(s_time * 5.0f), c = s_glow_y;
    strip(NULL, x0 - 20, c - h * .75f, x1 + 20, c + h * .75f, 140, rgba(255, 150, 30, .16f * a * p));
    /* The selected label starts just 26 units into the strip. Keep the dark letters on its light part. */
    strip(art(T_STRIP), x0, c - h * .5f, x1, c + h * .5f, 24, art(T_STRIP) ? rgba(255, 255, 255, a * (.8f + .18f * p)) : gold(.9f * a));
}
static void prompt(float x, float y, int g, int key, const char* t, float a, bool right)
{
    const bool kb = s_pad.kind == HK_KEYBOARD; const float h = 30;
    if (right) { const float w = text(x, y, 21, cream(a), t, 1); button(kb ? key : g, kb, x - w - 24, y, h, a); }
    else { const float w = button(kb ? key : g, kb, x, y, h, a, false); text(x + w + 9, y, 21, cream(a), t); }
}
static void title(const char* t, float a) { text(640, 58, 46, cream(a), t, .5f, true, NULL, .9f); }

static std::string value_text(int id)
{
    const SettingDef& d = lair_setting_defs[id]; char b[64];
    if (d.names) return d.names[lair_set[id] - d.lo];
    snprintf(b, sizeof b, d.unit ? d.unit : "%d", lair_set[id]); return b;
}

static void pages(float a, float dt)
{
    static int dragging = -1;
    if (!s_nav.held || s_nav.click || s_nav.dy || s_nav.u[U_PREV] || s_nav.u[U_NEXT]) dragging = -1;
    title("PC Settings", a);
    /* the page names */
    float w[N_PAGES], sum = 0; for (int i = 0; i < N_PAGES; i++) { w[i] = text(0, -500, 24, 0, k_pages[i].name) + 46; sum += w[i]; }
    float x = 640 - sum * .5f; const bool kb = s_pad.kind == HK_KEYBOARD;
    button(kb ? 'Q' : G_LB, kb, x - 30, 112, 27, a); button(kb ? 'E' : G_RB, kb, x + sum + 30, 112, 27, a);
    for (int i = 0; i < N_PAGES; i++) {
        const bool on = i == s_page, hov = over(x, 96, x + w[i], 128);
        text(x + w[i] * .5f, 112, 24, on ? gold(a) : cream(a * (hov ? .95f : .6f)), k_pages[i].name, .5f);
        if (on) strip(NULL, x + 6, 127, x + w[i] - 6, 129, w[i] * .35f, gold(.9f * a));
        if (hov && s_nav.click && !on) { s_page = i; s_glow_y = -1; }
        x += w[i];
    }
    if (s_nav.u[U_PREV]) { s_page = (s_page + N_PAGES - 1) % N_PAGES; s_glow_y = -1; }
    if (s_nav.u[U_NEXT]) { s_page = (s_page + 1) % N_PAGES; s_glow_y = -1; }

    const Page& pg = k_pages[s_page]; const int n = (int)pg.rows.size(); int& row = s_row[s_page]; if (row >= n) row = 0;
    const float x0 = 170, x1 = 1110, y0 = 146, y1 = 594, step = 46, top = 180;
    frame(x0, y0, x1, y1, a);
    if (s_nav.dy) row = (row + s_nav.dy + n) % n;
    if (dragging < 0 && (s_nav.moved || s_nav.click))
        for (int i = 0; i < n; i++) if (over(x0, top + i * step - step * .5f, x1, top + i * step + step * .5f)) row = i;
    int wheel_dx = 0;
    if (dragging < 0 && s_nav.wheel) {
        const float ry = top + row * step;
        if (pg.rows[row] < ACT_BUTTONS && over(620, ry - step * .5f, x1, ry + step * .5f)) wheel_dx = s_nav.wheel;
        else if (over(x0, y0, x1, y1)) row = (row - s_nav.wheel % n + n) % n;
    }
    glow(x0 + 14, x1 - 14, top + row * step, 36, a, dt);

    for (int i = 0; i < n; i++) {
        const int id = pg.rows[i]; const float y = top + i * step; const bool on = i == row;
        const ImU32 c = on ? rgba(24, 10, 2, a) : cream(a); const float sh = on ? 0 : .75f;
        if (id >= ACT_BUTTONS) {
            const char* t = id == ACT_BUTTONS ? "Buttons and Keys" : id == ACT_RESET ? "Restore All Defaults" : "Quit to Windows";
            text(210, y, 27, c, t, 0, true, NULL, sh);
            if (on && (s_nav.u[U_OK] || (s_nav.click && over(x0, y - step * .5f, x1, y + step * .5f)))) { s_yes = 0; s_back = M_PAGES; go(id == ACT_BUTTONS ? M_BUTTONS : id == ACT_RESET ? M_RESET : M_QUIT); return; }
            continue;
        }
        const SettingDef& d = lair_setting_defs[id]; const std::string v = value_text(id);
        const bool dead = needs(id) || (id == S_HDR_WHITE && !lair_set[S_HDR]) || (id == S_WINDOW && lair_set[S_DISPLAY] != 0);
        text(210, y, 27, dead && !on ? cream(a * .4f) : c, d.label, 0, true, NULL, sh);
        const float vx0 = 640, vx1 = 1070, mid = (vx0 + vx1) * .5f; const bool number = !d.names;
        int dx = s_nav.dx + (on ? wheel_dx : 0);
        if (number) {                                                            /* the game's slider: a meter and its emblem */
            const float mx0 = menu::track_start, mx1 = menu::track_end, f = (lair_set[id] - d.lo) / (float)(d.hi - d.lo), px = mx0 + (mx1 - mx0) * f;
            D->AddRectFilled(P(mx0 - 3, y - 7), P(mx1 + 3, y + 7), rgba(0, 0, 0, .55f * a), 7 * K);
            if (ImTextureData* m = art(T_METER)) image(m, mx0, y - 5, px, y + 5, rgba(255, 255, 255, a), .02f, .30f, .02f + .96f * f, .70f); else D->AddRectFilled(P(mx0, y - 4), P(px, y + 4), gold(a));
            if (ImTextureData* m = art(T_CURSOR)) image(m, px - 19, y - 19, px + 19, y + 19, rgba(255, 255, 255, a)); else D->AddCircleFilled(P(px, y), 9 * K, cream(a));
            text(vx1 - 36, y, 24, c, v.c_str(), .5f, true, NULL, sh);
            if (on && s_nav.click && over(x0, y - step * .5f, x1, y + step * .5f)) {
                const auto hit = menu::slider(s_nav.mx);
                if (hit == menu::Slider::track) dragging = id;
                if (hit == menu::Slider::less) dx = -1;
                if (hit == menu::Slider::more) dx = 1;
            }
            if (on && dragging == id) lair_setting_put(id, menu::slider_value(s_nav.mx, d.lo, d.hi, d.step));
        } else text(mid, y, 25, dead && !on ? cream(a * .4f) : c, v.c_str(), .5f, true, NULL, sh);
        if (on) {
            const bool lo = lair_set[id] > d.lo, hi = lair_set[id] < d.hi; const float ax0 = menu::left_arrow, ax1 = number ? menu::right_arrow : vx1 - 8, pulse = .8f + .2f * sinf(s_time * 6);
            const float s = 23;
            for (int side = 0; side < 2; side++) if (side ? hi : lo) {
                const float cx = side ? ax1 : ax0;
                if (art(T_LEFT) && art(T_RIGHT)) image(art(side ? T_RIGHT : T_LEFT), cx - s, y - s, cx + s, y + s, rgba(120, 26, 0, a * pulse));
                else text(cx, y, 27, c, side ? ">" : "<", .5f);
            }
            const bool wrap = d.names && s_nav.u[U_OK];
            if (s_nav.click && !number) { if (over(vx0 - 20, y - step * .5f, mid, y + step * .5f)) dx = -1; else if (over(mid, y - step * .5f, vx1 + 20, y + step * .5f)) dx = 1; }
            if (dx) lair_setting_put(id, lair_set[id] + dx * d.step);
            else if (wrap) lair_setting_put(id, lair_set[id] == d.hi ? d.lo : lair_set[id] + d.step);
            if (s_nav.u[U_RESET]) lair_setting_put(id, d.def);
        }
    }
    const int id = pg.rows[row];
    wrapped(640, 620, 21, 900, cream(.85f * a), id == ACT_BUTTONS ? "Choose the button and the keys for every move." : id == ACT_RESET ? "Every setting and button back to how it came." :
            id == ACT_QUIT ? "Leaves the game. Progress since the last save is lost." : needs(id) ? needs(id) : lair_setting_defs[id].help);
    prompt(60, 676, G_B, VK_ESCAPE, s_resume ? "Back to the Game" : "Back", a, false);
    if (id < ACT_BUTTONS) prompt(1220, 676, G_X, VK_DELETE, "Default", a, true); else prompt(1220, 676, G_A, VK_RETURN, "Select", a, true);
    if (s_nav.u[U_BACK]) close_menu();
}

static void buttons(float a, float dt)
{
    title("Buttons and Keys", a);
    const float x0 = 170, x1 = 1110, y0 = 118, y1 = 624, top = 158, step = 23.2f; static const float cx[3] = { 700, 860, 1010 };
    frame(x0, y0, x1, y1, a);
    text(210, 136, 19, gold(a), "Move"); text(cx[0], 136, 19, gold(a), "Controller", .5f); text(cx[1], 136, 19, gold(a), "Key", .5f); text(cx[2], 136, 19, gold(a), "Second Key", .5f);
    const bool cap = s_mode == M_CAPTURE;
    bool clicked = false;
    if (!cap) {
        s_brow = (s_brow + s_nav.dy + B_COUNT) % B_COUNT; s_bcol = (s_bcol + s_nav.dx + 3) % 3;
        if (s_nav.wheel && over(x0, y0, x1, y1)) s_brow = (s_brow - s_nav.wheel % B_COUNT + B_COUNT) % B_COUNT;
        if (s_nav.moved || s_nav.click)
            for (int i = 0; i < B_COUNT; i++) for (int k = i < B_PAD ? 0 : 1; k < 3; k++)
                if (over(cx[k] - 74, top + i * step - step * .5f, cx[k] + 74, top + i * step + step * .5f)) {
                    s_brow = i; s_bcol = k; clicked = s_nav.click;
                }
        if (s_brow >= B_PAD && !s_bcol) s_bcol = 1;
    }
    glow(x0 + 14, x1 - 14, top + s_brow * step, 22, a, dt);
    for (int i = 0; i < B_COUNT; i++) {
        const float y = top + i * step; const bool on = i == s_brow; const ImU32 c = on ? rgba(24, 10, 2, a) : cream(a); const float sh = on ? 0 : .75f;
        text(210, y, 20, c, k_does[i], 0, true, NULL, sh);
        for (int k = 0; k < 3; k++) {
            if (!k && i >= B_PAD) { text(cx[0], y, 17, c, "Left Stick", .5f, true, NULL, sh); continue; }
            const bool sel = on && k == s_bcol;
            if (sel) D->AddRect(P(cx[k] - 72, y - 11), P(cx[k] + 72, y + 11), rgba(110, 22, 0, a), 3 * K, 2.0f * K);
            if (sel && cap) { text(cx[k], y, 17, rgba(110, 22, 0, a * (.6f + .4f * sinf(s_time * 9))), "Press...", .5f, true, NULL, 0); continue; }
            if (!k) button(lair_pad[i], false, cx[0], y, 21, a);
            else text(cx[k], y, 18, c, lair_key_name(lair_key[i][k - 1]), .5f, true, NULL, sh);
        }
    }
    if (cap) {
        wrapped(640, 648, 20, 900, cream(a), s_bcol ? "Press the new key or mouse button. Esc leaves it as it was." : "Press the new button on the controller. Esc leaves it as it was.");
        const int v = lair_host_captured();
        if (v < 0) return;
        lair_host_capture(false); memcpy(s_seen, s_pad.ui_presses, sizeof s_seen); s_lb_was = true; s_mode = M_BUTTONS;
        if (v == 0x100 + VK_ESCAPE || (v >= 0x100) != (s_bcol > 0)) return;
        if (!s_bcol) { for (int i = 0; i < B_PAD; i++) if (i != s_brow && lair_pad[i] == v) lair_pad[i] = lair_pad[s_brow]; lair_pad[s_brow] = v; }      /* the two swap */
        else { const int key = v & 0xFF; for (auto& k : lair_key) for (int& o : k) if (o == key) o = 0; lair_key[s_brow][s_bcol - 1] = key; }
        lair_settings_save(); return;
    }
    prompt(60, 676, G_B, VK_ESCAPE, "Back", a, false); prompt(1220, 676, G_A, VK_RETURN, "Change", a, true); prompt(1000, 676, G_X, VK_DELETE, "All Defaults", a, true);
    if (s_nav.u[U_BACK]) { go(M_PAGES); return; }
    if (s_nav.u[U_RESET]) { s_yes = 0; s_back = M_BUTTONS; go(M_RESET); return; }
    if (s_nav.u[U_OK] || clicked) { lair_host_capture(true); s_mode = M_CAPTURE; }
}

static void question(float a, float dt, const char* t, const char* detail)
{
    frame(340, 240, 940, 480, a); text(640, 292, 34, cream(a), t, .5f); wrapped(640, 336, 21, 520, cream(.85f * a), detail);
    if (s_nav.dx || s_nav.dy) s_yes = !s_yes;
    static const char* const k[2] = { "No", "Yes" };
    const int hit = s_nav.mouse ? menu::choice(s_nav.mx, s_nav.my) : -1;
    if (hit >= 0 && (s_nav.click || s_nav.moved)) s_yes = hit;
    for (int i = 0; i < 2; i++) { const float x = menu::choice_x(i);
        if (s_yes == i) strip(art(T_STRIP), x - 110, 407, x + 110, 443, 60, art(T_STRIP) ? rgba(255, 255, 255, .92f * a) : gold(.9f * a));
        text(x, 425, 28, s_yes == i ? rgba(24, 10, 2, a) : cream(a), k[i], .5f, true, NULL, s_yes == i ? 0 : .75f); }
    const bool ok = s_nav.u[U_OK] || (s_nav.click && hit >= 0); const Mode m = s_mode, back = s_back;
    if (s_nav.u[U_BACK] || (ok && !s_yes)) { if (back == M_CLOSED) close_menu(); else go(back); return; }
    if (!ok) return;
    if (m == M_QUIT) { ps3_host_quit("the player quit"); return; }
    if (back != M_BUTTONS) for (int i = 0; i < S_COUNT; i++) lair_setting_put(i, lair_setting_defs[i].def);
    lair_buttons_default(); lair_settings_save(); go(back);
}

/* ---- the game asks for a line of text (its codes) ---------------------------------------------------- */

static SRWLOCK s_osk_lock = SRWLOCK_INIT; static OskNativeRequest s_osk_asked;       /* written by the game's thread */
static volatile LONG s_osk_on; static OskNativeRequest s_osk; static std::string s_line;
static int s_kx, s_ky; static bool s_caps, s_key_was[256];

static bool key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static std::string utf8(const uint16_t* t) { char b[1600]; const int n = WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)t, -1, b, sizeof b, NULL, NULL); return n > 0 ? b : ""; }
static void line_open(void)
{
    AcquireSRWLockShared(&s_osk_lock); s_osk = s_osk_asked; ReleaseSRWLockShared(&s_osk_lock);
    s_line.clear(); for (const uint16_t* p = s_osk.initial; *p; p++) if (*p >= 32 && *p < 127) s_line += (char)*p;
    for (int i = 0; i < 256; i++) s_key_was[i] = key_down(i);                       /* the key that chose the entry is still down */
    s_kx = s_ky = 0; s_caps = s_resume = false; go(M_TEXT);
}
static void line_close(bool ok)
{
    uint16_t t[513]; uint32_t n = 0; for (const char c : s_line) if (n < 512) t[n++] = (uint8_t)c;
    InterlockedExchange(&s_osk_on, 0); go(M_CLOSED); osk_native_did_finish(s_osk.token, ok ? 0 : 1, t, n);
}
static void line_page(float a)
{
    static const char* const rows[4] = { "1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.-" };
    static const char* const last[4] = { "Capitals", "Space", "Delete", "Done" };
    const auto put = [](char c) { if (s_line.size() < s_osk.limit) s_line += c; };
    const auto cut = [] { if (!s_line.empty()) s_line.pop_back(); };
    /* A keyboard types; what its letters mean in a menu does not count here. */
    int done = 0; const bool shift = key_down(VK_SHIFT), typing = lair_host_focused() && !key_down(VK_CONTROL) && !key_down(VK_MENU);
    for (int k = 8; k < 256; k++) {
        const bool d = key_down(k), hit = d && !s_key_was[k] && typing; s_key_was[k] = d; if (!hit) continue;
        if (k >= 'A' && k <= 'Z') put((char)(shift ? k : k + 32)); else if (k >= '0' && k <= '9') put((char)k);
        else if (k >= VK_NUMPAD0 && k <= VK_NUMPAD9) put((char)('0' + k - VK_NUMPAD0));
        else if (k == VK_OEM_MINUS || k == VK_SUBTRACT) put('-'); else if (k == VK_OEM_PERIOD || k == VK_DECIMAL) put('.');
        else if (k == VK_OEM_COMMA) put(','); else if (k == VK_OEM_7) put('\'');
        else if (k == VK_SPACE) put(' '); else if (k == VK_BACK || k == VK_DELETE) cut(); else if (k == VK_RETURN) done = 1; else if (k == VK_ESCAPE) done = -1;
    }
    const bool kb = s_pad.kind == HK_KEYBOARD; if (kb) { for (bool& u : s_nav.u) u = false; s_nav.dx = s_nav.dy = 0; }

    const std::string ask = utf8(s_osk.message); if (!ask.empty()) text(640, 160, 32, cream(a), ask.c_str(), .5f);
    frame(290, 210, 990, 266, a);
    const float w = text(640, 238, 30, cream(a), s_line.c_str(), .5f, false);
    if (fmodf(s_time, 1.0f) < .55f) D->AddRectFilled(P(642 + w * .5f, 222), P(644 + w * .5f, 254), gold(a));

    s_ky = (s_ky + s_nav.dy + 5) % 5; s_kx = menu::keyboard_column(s_kx, s_ky, s_nav.dx); int hit = -1;
    for (int y = 0; y < 5; y++) for (int x = 0; x < (y < 4 ? 10 : 4); x++) {
        const float cw = y < 4 ? 64.f : 160.f, cx = 320 + (x + .5f) * cw, cy = 316 + y * 58.f;
        if ((s_nav.moved || s_nav.click) && over(cx - cw * .5f, cy - 27, cx + cw * .5f, cy + 27)) { s_ky = y; s_kx = y < 4 ? x : x * 5 / 2 + 1; if (s_nav.click) hit = y * 10 + x; }
        const bool on = y == s_ky && (y < 4 ? x == s_kx : x == s_kx * 2 / 5) && (!kb || s_nav.mouse);
        if (on && s_nav.u[U_OK]) hit = y * 10 + x;
        if (on) strip(art(T_STRIP), cx - cw * .5f, cy - 20, cx + cw * .5f, cy + 20, cw * .3f, art(T_STRIP) ? rgba(255, 255, 255, .92f * a) : gold(.85f * a));
        char one[2] = { 0, 0 }; if (y < 4) { one[0] = rows[y][x]; if (s_caps && one[0] >= 'a' && one[0] <= 'z') one[0] -= 32; }
        text(cx, cy, y < 4 ? 30.f : 25.f, on ? rgba(24, 10, 2, a) : y == 4 && !x && s_caps ? gold(a) : cream(a), y < 4 ? one : last[x], .5f, y == 4, NULL, on ? 0 : .75f);
    }
    if (hit >= 40) { if (hit == 40) s_caps = !s_caps; else if (hit == 41) put(' '); else if (hit == 42) cut(); else done = 1; }
    else if (hit >= 0) { char c = rows[hit / 10][hit % 10]; if (s_caps && c >= 'a' && c <= 'z') c -= 32; put(c); }
    if (s_nav.u[U_RESET]) cut(); if (s_nav.u[U_BACK]) done = -1;

    prompt(60, 676, G_B, VK_ESCAPE, "Cancel", a, false);
    if (!kb) prompt(1000, 676, G_X, VK_BACK, "Delete", a, true); prompt(1220, 676, G_A, VK_RETURN, kb ? "Done" : "Select", a, true);
    if (done) line_close(done > 0);
}

/* ---- a save file that could not be read or written ----------------------------------------------------- */

static volatile LONG s_bad_file; static volatile LONG64 s_bad_until;                 /* 1 reading, 2 writing */
static bool bad_file(void) { return (LONG64)GetTickCount64() < s_bad_until; }
static void bad_file_line(void)
{
    frame(230, 34, 1050, 90, 1);
    wrapped(640, 62, 21, 790, cream(1), s_bad_file == 2 ? "The game could not be saved: the drive is full, or another program holds the file."
                                                        : "A saved game could not be read: another program may hold the file.");
}

/* ---- once per shown frame -------------------------------------------------------------------------- */

static float s_fps; static LARGE_INTEGER s_qf, s_ql;

static void step(const rsx_overlay_frame* f, float dt)
{
    ImGuiIO& io = ImGui::GetIO(); const float W = io.DisplaySize.x, H = io.DisplaySize.y;
    D = ImGui::GetBackgroundDrawList(); K = H / 720; if (W / H < 16 / 9.0f) K = W / 1280; OX = (W - 1280 * K) * .5f; OY = (H - 720 * K) * .5f;
    s_time += dt; navigate(dt);
    if (s_nav.u[U_TOGGLE] && s_mode != M_CAPTURE && s_mode != M_TEXT) {
        if (s_mode == M_CLOSED) { s_resume = lair_in_play(); if (s_resume) lair_press(PS_START, 120); go(M_PAGES); } else { lair_host_capture(false); close_menu(); }
    }
    if (const LONG ask = InterlockedExchange(&s_ask, 0)) if (s_mode == M_CLOSED) { s_resume = false; s_yes = 0; s_back = M_CLOSED; for (bool& u : s_nav.u) u = false; s_nav.dx = s_nav.dy = 0; go(ask == 1 ? M_PAGES : M_QUIT); }
    if (s_osk_on && s_mode == M_CLOSED) { line_open(); for (bool& u : s_nav.u) u = false; s_nav.dx = s_nav.dy = 0; }
    else if (!s_osk_on && s_mode == M_TEXT) go(M_CLOSED);                        /* the game gave up waiting */
    if (s_mode == M_CLOSED) s_fade = 0; else if ((s_fade += dt * 6) > 1) s_fade = 1;
    if (s_mode != M_CLOSED) {
        backdrop(W, H, (s_mode == M_QUIT && s_back == M_CLOSED ? .6f : 1.0f) * s_fade);
        switch (s_mode) {
        case M_PAGES: pages(s_fade, dt); break;
        case M_BUTTONS: case M_CAPTURE: buttons(s_fade, dt); break;
        case M_QUIT: question(s_fade, dt, "Quit to Windows?", "Progress since the last save is lost."); break;
        case M_RESET: if (s_back == M_BUTTONS) question(s_fade, dt, "Restore the Buttons?", "Every button and key goes back to how it came.");
                      else question(s_fade, dt, "Restore All Defaults?", "Every setting and every button goes back to how it came."); break;
        case M_TEXT: line_page(s_fade); break;
        default: break;
        }
    }
    if (bad_file()) bad_file_line();
    if (lair_set[S_SHOW_FPS]) { char b[32]; snprintf(b, sizeof b, "%.0f FPS", s_fps); text(12 - OX / K, 18 - OY / K, 20, gold(.95f), b, 0, false); }
}

/* The pointer: held in the window while the mouse flies the dragon, only hidden otherwise. */
static void pointer(void)
{
    HostPad p; lair_host_pad_peek(&p);
    const bool look = s_mode == M_CLOSED && p.kind == HK_KEYBOARD && lair_in_play() && lair_host_focused();
    static int was = -1; if ((int)look != was) { was = look; rsx_host_mouse_capture(look); }
    if (s_mode == M_CLOSED) rsx_host_mouse_hide(1);
}
/* Half way on the slider is about half as loud to the ear. */
extern "C" volatile float g_audio_gain;
static void loudness(void)
{
    const float v = lair_set[S_VOLUME] * .01f;
    g_audio_gain = lair_set[S_MUTE_BACK] && !lair_host_focused() ? 0 : v * v;
}
/* Pauses when nobody is at the controls: another program is in front, or the controller in use went away. A mission that only
 * begins then is paused too, after a second, when it takes the button. Never twice while play goes on: Start would also end
 * the pause. */
static void unattended_pause(bool pad_lost)
{
    static bool was, done; static ULONGLONG since; const ULONGLONG t = GetTickCount64();
    const bool nobody = lair_host_focused() ? pad_lost : lair_set[S_PAUSE_BACK] != 0;
    if (!nobody || s_mode != M_CLOSED || !lair_in_play()) { since = 0; done = false; }
    else {
        if (!since) since = t;
        if (!done && (!was || t - since > 1000)) { done = true; lair_press(PS_START, 250); }
    }
    was = nobody;
}

void lair_ui_background(bool pad_lost) { unattended_pause(pad_lost); loudness(); }

static ImGuiContext* s_ctx; static ID3D12DescriptorHeap* s_heap; static UINT s_inc; static std::vector<int> s_free; static DXGI_FORMAT s_fmt; static bool s_failed;

static bool ready(const rsx_overlay_frame* f)
{
    if (s_failed) return false; ID3D12Device* dev = (ID3D12Device*)f->device;
    if (!s_ctx) {
        s_ctx = ImGui::CreateContext(); ImGui::SetCurrentContext(s_ctx); ImGuiIO& io = ImGui::GetIO(); io.IniFilename = NULL; io.LogFilename = NULL;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoKeyboard;
        char dir[MAX_PATH]; GetWindowsDirectoryA(dir, MAX_PATH); const std::string fonts = std::string(dir) + "\\Fonts\\";
        auto load = [&](std::initializer_list<const char*> names) { for (const char* n : names) if (GetFileAttributesA((fonts + n).c_str()) != INVALID_FILE_ATTRIBUTES) if (ImFont* x = io.Fonts->AddFontFromFileTTF((fonts + n).c_str(), 32)) return x; return io.Fonts->AddFontDefault(); };
        f_text = load({ "pala.ttf", "constan.ttf", "georgia.ttf", "times.ttf" }); f_italic = load({ "palai.ttf", "constani.ttf", "georgiai.ttf", "timesi.ttf" });
    }
    ImGui::SetCurrentContext(s_ctx);
    if (!s_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 160, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_heap)))) { s_failed = true; fprintf(stderr, "[ui] no descriptor heap: PC SETTINGS cannot be drawn\n"); return false; }
        s_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); for (int i = 159; i >= 0; i--) s_free.push_back(i);
    }
    if (s_fmt != (DXGI_FORMAT)f->format) {
        if (s_fmt) ImGui_ImplDX12_Shutdown();
        ImGui_ImplDX12_InitInfo ii; ii.Device = dev; ii.CommandQueue = (ID3D12CommandQueue*)f->queue; ii.NumFramesInFlight = (int)f->frames_in_flight + 2; ii.RTVFormat = (DXGI_FORMAT)f->format;
        ii.DSVFormat = DXGI_FORMAT_UNKNOWN; ii.SrvDescriptorHeap = s_heap;
        ii.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* c, D3D12_GPU_DESCRIPTOR_HANDLE* g) {
            const int i = s_free.empty() ? 0 : s_free.back(); if (!s_free.empty()) s_free.pop_back();
            c->ptr = s_heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)i * s_inc; g->ptr = s_heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)i * s_inc; };
        ii.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE c, D3D12_GPU_DESCRIPTOR_HANDLE) { s_free.push_back((int)((c.ptr - s_heap->GetCPUDescriptorHandleForHeapStart().ptr) / s_inc)); };
        if (!ImGui_ImplDX12_Init(&ii)) { s_failed = true; fprintf(stderr, "[ui] the drawing layer did not start: no PC SETTINGS\n"); return false; }
        s_fmt = (DXGI_FORMAT)f->format;
    }
    return true;
}

static void on_frame(const rsx_overlay_frame* f, void*)
{
    LARGE_INTEGER q; QueryPerformanceCounter(&q); if (!s_qf.QuadPart) { QueryPerformanceFrequency(&s_qf); s_ql = q; }
    float dt = (float)((double)(q.QuadPart - s_ql.QuadPart) / (double)s_qf.QuadPart); s_ql = q;
    static float acc; static int cnt; acc += dt; if (++cnt, acc >= .5f) { s_fps = cnt / acc; acc = 0; cnt = 0; }
    if (dt > .1f) dt = .1f; if (dt < .0005f) dt = .0005f;
    pointer(); lair_settings_follow_screen();
    /* nothing of ours on screen: only look for the keys that open it */
    if (s_mode == M_CLOSED && !s_ask && !s_osk_on && !bad_file() && !lair_set[S_SHOW_FPS]) { HostPad p; lair_host_pad_peek(&p); if (p.ui_presses[U_TOGGLE] == s_seen[U_TOGGLE]) { memcpy(s_seen, p.ui_presses, sizeof s_seen); if (f->drew) *f->drew = 0; return; } }
    if (f->api != RSX_OVERLAY_D3D12 || !f->width || !f->height || !ready(f)) { if (f->drew) *f->drew = 0; return; }
    ImGuiIO& io = ImGui::GetIO(); io.DeltaTime = dt; io.DisplaySize = ImVec2((float)f->width, (float)f->height);
    ImGui_ImplDX12_NewFrame(); ImGui::NewFrame(); step(f, dt); ImGui::Render();
    ImDrawData* dd = ImGui::GetDrawData();
    if (!dd || dd->TotalVtxCount <= 0) { if (f->drew) *f->drew = 0; return; }
    ID3D12GraphicsCommandList* list = (ID3D12GraphicsCommandList*)f->list; list->SetDescriptorHeaps(1, &s_heap);
    ImGui_ImplDX12_RenderDrawData(dd, list);
    if (f->drew) *f->drew = 1;
}

/* Called by the game's own threads: they leave a request here and go on. */
extern "C" void (*g_osk_host_open)(const OskNativeRequest*); extern "C" void (*g_osk_host_close)(uint64_t);
extern "C" void (*g_savedata_error_hook)(int is_save);
static void osk_open(const OskNativeRequest* r)
{
    AcquireSRWLockExclusive(&s_osk_lock); s_osk_asked = *r; ReleaseSRWLockExclusive(&s_osk_lock);
    osk_native_did_open(r->token);                               /* at once: the game waits for this without a time limit */
    if (s_failed) osk_native_did_finish(r->token, 1, NULL, 0); else InterlockedExchange(&s_osk_on, 1);
}
static void osk_close(uint64_t) { InterlockedExchange(&s_osk_on, 0); }
static void save_error(int is_save) { InterlockedExchange(&s_bad_file, is_save ? 2 : 1); InterlockedExchange64(&s_bad_until, (LONG64)GetTickCount64() + 8000); }

void lair_ui_start(void)
{
    g_osk_host_open = osk_open; g_osk_host_close = osk_close; g_savedata_error_hook = save_error;
    rsx_host_window_escape_closes(0);
    rsx_overlay_set(on_frame, NULL);
}
