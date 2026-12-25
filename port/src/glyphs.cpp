/* The game's button pictures drawn again as distance fields, for the settings page: the same shapes, sharp at any size. The
 * letters are the system's Arial, as the originals look. */
#include "glyphs.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <string>

struct V { float r, g, b; };
static const V WHITE = { .96f, .96f, .94f }, BLACK = { .02f, .02f, .02f }, GREY = { .62f, .62f, .60f };

struct Canvas {
    int w, h; std::vector<uint8_t>& px;                 /* unit: the height is 1, the origin the centre, y down */
    Canvas(int w_, int h_, std::vector<uint8_t>& p) : w(w_), h(h_), px(p) { px.assign((size_t)w * h * 4, 0); }
    void blend(size_t i, const V& c, float a)
    {
        if (a <= 0) return; if (a > 1) a = 1;
        uint8_t* p = &px[i * 4]; const float ba = p[3] / 255.0f, oa = a + ba * (1 - a);
        const float s[3] = { c.r, c.g, c.b };
        for (int k = 0; k < 3; k++) p[k] = (uint8_t)(((s[k] * a + p[k] / 255.0f * ba * (1 - a)) / oa) * 255 + .5f);
        p[3] = (uint8_t)(oa * 255 + .5f);
    }
    template <class F> void fill(const V& c, F dist, float alpha = 1)
    {
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            const float u = (x + .5f - w * .5f) / h, v = (y + .5f - h * .5f) / h;
            blend((size_t)y * w + x, c, (.5f - dist(u, v) * h) * alpha);
        }
    }
    void text(const wchar_t* t, float cx, float cy, float height, float max_w, const V& c, bool bold = true);
};

/* The letters' coverage from GDI, four samples each way per pixel. */
void Canvas::text(const wchar_t* t, float cx, float cy, float height, float max_w, const V& c, bool bold)
{
    const int S = 4, W = w * S, H = h * S;
    BITMAPINFO bi = {}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB };
    void* bits = NULL; HDC dc = CreateCompatibleDC(NULL); HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!dc || !bm || !bits) { if (bm) DeleteObject(bm); if (dc) DeleteDC(dc); return; }
    HGDIOBJ old = SelectObject(dc, bm); memset(bits, 0, (size_t)W * H * 4);
    int fh = (int)(height * H / .716f), fw = 0;                                  /* .716: Arial's capitals to its em */
    RECT ink = {}; HFONT f = NULL;
    for (int pass = 0; pass < 2; pass++) {
        f = CreateFontW(-fh, fw, 0, 0, bold ? FW_BOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY, 0, L"Arial");
        HGDIOBJ of = SelectObject(dc, f); SIZE sz = {}; GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz);
        TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
        if (!pass && sz.cx > max_w * H) {                                        /* too wide: narrower letters, then smaller ones */
            float k = max_w * H / sz.cx; if (k < .72f) { fh = (int)(fh * k / .72f); k = .72f; }
            SelectObject(dc, of); DeleteObject(f);
            f = CreateFontW(-fh, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, L"Arial"); of = SelectObject(dc, f); GetTextMetricsW(dc, &tm);
            fw = (int)(tm.tmAveCharWidth * k); SelectObject(dc, of); DeleteObject(f); continue;
        }
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255)); SetTextAlign(dc, TA_CENTER | TA_BASELINE);
        TextOutW(dc, (int)((cx * h + w * .5f) * S), (int)((cy * h + h * .5f) * S + fh * .716f * .5f), t, (int)wcslen(t));
        GdiFlush(); SelectObject(dc, of); DeleteObject(f); break;
    }
    const uint32_t* b = (const uint32_t*)bits;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int n = 0; for (int j = 0; j < S; j++) for (int i = 0; i < S; i++) n += (b[(size_t)(y * S + j) * W + x * S + i] & 0xFF) > 127;
        blend((size_t)y * w + x, c, n / (float)(S * S));
    }
    SelectObject(dc, old); DeleteObject(bm); DeleteDC(dc);
}

static float hexagon(float x, float y, float r)                                  /* a corner at the top; r: centre to side */
{
    x = fabsf(x); y = fabsf(y); const float kx = -.866025404f, ky = .5f, kz = .577350269f;      /* flat sides left and right */
    const float t = y; y = x; x = t;                                             /* (the formula's hexagon has its corners at the sides) */
    const float d = 2 * fminf(kx * x + ky * y, 0); x -= d * kx; y -= d * ky;
    const float c = x < -kz * r ? -kz * r : x > kz * r ? kz * r : x; const float px = x - c, py = y - r;
    return copysignf(sqrtf(px * px + py * py), py);
}
static float box(float x, float y, float hw, float hh, float r)
{
    const float qx = fabsf(x) - hw + r, qy = fabsf(y) - hh + r;
    const float ax = qx > 0 ? qx : 0, ay = qy > 0 ? qy : 0; return sqrtf(ax * ax + ay * ay) + fminf(fmaxf(qx, qy), 0) - r;
}
static float circle(float x, float y, float r) { return sqrtf(x * x + y * y) - r; }
/* L2's shape: a box whose lower edge bulges. */
static float shield(float x, float y, float hw, float hh)
{
    const float R = hw * 2.6f, cy = hh - R; const float bottom = circle(x, y - cy, R);
    return fmaxf(fmaxf(fabsf(x) - hw, -y - hh), y > 0 ? bottom : -1.0f);
}
static float cross(float x, float y, float arm, float half) { return fminf(box(x, y, arm, half, .02f), box(x, y, half, arm, .02f)); }

static void hex_frame(Canvas& c)
{
    c.fill(BLACK, [](float x, float y) { return hexagon(x, y, .432f); });
    c.fill(WHITE, [](float x, float y) { return hexagon(x, y, .410f); });
    c.fill(BLACK, [](float x, float y) { return circle(x, y, .378f); });
}

static void wide_key(Canvas& c, const wchar_t* t)
{
    const float hw = (float)c.w / c.h * .5f - .05f;
    c.fill(BLACK, [=](float x, float y) { return box(x, y, hw + .02f, .30f, .03f); }); c.fill(WHITE, [=](float x, float y) { return box(x, y, hw, .28f, .02f); });
    c.fill(BLACK, [=](float x, float y) { return box(x, y, hw - .035f, .245f, .01f); }); c.text(t, 0, 0, .24f, hw * 1.75f, WHITE);
}

static void draw(Canvas& c, int g)
{
    const float a = (float)c.w / c.h, hw = a * .5f - .03f;
    switch (g) {
    case G_A: hex_frame(c); c.fill(WHITE, [](float x, float y) { return cross((x + y) * .7071f, (x - y) * .7071f, .305f, .028f); }); return;
    case G_B: hex_frame(c); c.fill(WHITE, [](float x, float y) { return fabsf(circle(x, y, .250f)) - .029f; }); return;
    case G_X: hex_frame(c); c.fill(WHITE, [](float x, float y) { return fabsf(box(x, y, .203f, .203f, .004f)) - .027f; }); return;
    case G_Y: hex_frame(c); c.fill(WHITE, [](float x, float y) {                                    /* a triangle, its point up */
            const float k = 1.7320508f, r = .235f; float px = fabsf(x) - r, py = -(y - .055f) + r / k;
            if (px + k * py > 0) { const float t = (px - k * py) * .5f; py = (-k * px - py) * .5f; px = t; }
            px -= px < -2 * r ? -2 * r : px > 0 ? 0 : px; return fabsf(-sqrtf(px * px + py * py) * (py < 0 ? -1.0f : 1.0f)) - .028f; });
        return;
    case G_VIEW:
        wide_key(c, L"SELECT"); return;
    case G_MENU: wide_key(c, L"START"); return;
    case G_LB: case G_RB: {
        const float hh = a > 1.3f ? .47f : a * .28f;
        c.fill(BLACK, [=](float x, float y) { return box(x, y, hw + .02f, hh + .02f, .03f); });
        c.fill(WHITE, [=](float x, float y) { return box(x, y, hw, hh, .02f); });
        const float t = hh * .12f; c.fill(BLACK, [=](float x, float y) { return box(x, y, hw - t, hh - t, .01f); });
        c.text(g == G_LB ? L"L1" : L"R1", 0, 0, hh * 1.12f, hw * 1.6f, WHITE); return; }
    case G_LT: case G_RT: {
        const float hh = .40f, w2 = fminf(hw, .36f);
        c.fill(BLACK, [=](float x, float y) { return shield(x, y, w2 + .02f, hh + .02f); });
        c.fill(WHITE, [=](float x, float y) { return shield(x, y, w2, hh); });
        c.fill(BLACK, [=](float x, float y) { return shield(x, y, w2 - .035f, hh - .035f); });
        c.text(g == G_LT ? L"L2" : L"R2", 0, -.02f, .32f, w2 * 1.55f, WHITE); return; }
    case G_L3: case G_R3: {
        c.fill(BLACK, [](float x, float y) { return box(x, y, .47f, .47f, .03f); });
        c.fill(WHITE, [](float x, float y) { return box(x, y, .45f, .45f, .02f); });
        c.fill(BLACK, [](float x, float y) { return box(x, y, .415f, .415f, .01f); });
        c.text(g == G_L3 ? L"L3" : L"R3", 0, -.21f, .27f, .7f, WHITE);
        c.fill(GREY, [](float x, float y) { return box(x, y - .24f, .085f, .12f, .02f); });                         /* the stick */
        c.fill(WHITE, [](float x, float y) { const float d = sqrtf(x * x / (.26f * .26f) + (y - .11f) * (y - .11f) / (.075f * .075f)); return (d - 1) * .075f; });
        c.fill(WHITE, [](float x, float y) { return box(x, y - .36f, .26f, .025f, .01f); });
        return; }
    case G_UP: case G_DOWN: case G_LEFT: case G_RIGHT: case G_DPAD: {
        c.fill(BLACK, [](float x, float y) { return cross(x, y, .47f, .175f); });
        c.fill(WHITE, [](float x, float y) { return cross(x, y, .45f, .155f); });
        c.fill(BLACK, [](float x, float y) { return cross(x, y, .418f, .123f); });
        const float dx = g == G_LEFT ? -.27f : g == G_RIGHT ? .27f : 0, dy = g == G_UP ? -.27f : g == G_DOWN ? .27f : 0;
        if (g != G_DPAD) c.fill(WHITE, [=](float x, float y) { return box(x - dx, y - dy, dx ? .125f : .10f, dy ? .125f : .10f, .015f); });
        return; }
    case G_LS: case G_RS: {
        c.fill(BLACK, [](float x, float y) { return circle(x, y, .47f); });
        c.fill(WHITE, [](float x, float y) { return fabsf(circle(x, y, .43f)) - .018f; });
        c.fill(WHITE, [](float x, float y) { return circle(x, y, .30f); });
        c.fill(BLACK, [](float x, float y) { return circle(x, y, .265f); });
        c.text(g == G_LS ? L"L" : L"R", 0, 0, .30f, .5f, WHITE); return; }
    case G_PLUS:
        c.fill(BLACK, [](float x, float y) { return cross(x, y, .30f, .10f); }); c.fill(WHITE, [](float x, float y) { return cross(x, y, .27f, .07f); }); return;
    }
}

float lair_glyph_shape(int g) { return g == G_LB || g == G_RB || g == G_VIEW || g == G_MENU ? 1.55f : g == G_LT || g == G_RT ? .9f : 1.0f; }

void lair_glyph(int g, int w, int h, std::vector<uint8_t>* rgba) { Canvas c(w, h, *rgba); draw(c, g); }

const char* lair_key_name(int vk)
{
    static const struct { int vk; const char* n; } k[] = {
        { 0, "-" }, { VK_LBUTTON, "LEFT MOUSE" }, { VK_RBUTTON, "RIGHT MOUSE" }, { VK_MBUTTON, "MIDDLE MOUSE" }, { VK_XBUTTON1, "MOUSE 4" }, { VK_XBUTTON2, "MOUSE 5" },
        { VK_BACK, "BACKSPACE" }, { VK_TAB, "TAB" }, { VK_RETURN, "ENTER" }, { VK_PAUSE, "PAUSE" }, { VK_CAPITAL, "CAPS" }, { VK_ESCAPE, "ESC" }, { VK_SPACE, "SPACE" },
        { VK_PRIOR, "PAGE UP" }, { VK_NEXT, "PAGE DOWN" }, { VK_END, "END" }, { VK_HOME, "HOME" }, { VK_LEFT, "LEFT" }, { VK_UP, "UP" }, { VK_RIGHT, "RIGHT" }, { VK_DOWN, "DOWN" },
        { VK_INSERT, "INSERT" }, { VK_DELETE, "DELETE" }, { VK_LSHIFT, "SHIFT" }, { VK_RSHIFT, "RIGHT SHIFT" }, { VK_LCONTROL, "CTRL" }, { VK_RCONTROL, "RIGHT CTRL" },
        { VK_LMENU, "ALT" }, { VK_RMENU, "RIGHT ALT" }, { VK_NUMLOCK, "NUM LOCK" }, { VK_MULTIPLY, "NUM *" }, { VK_ADD, "NUM +" }, { VK_SUBTRACT, "NUM -" }, { VK_DECIMAL, "NUM ." }, { VK_DIVIDE, "NUM /" } };
    for (const auto& e : k) if (e.vk == vk) return e.n;
    static char b[8][12]; static int n; char* o = b[n++ & 7];
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { snprintf(o, 12, "NUM %d", vk - VK_NUMPAD0); return o; }
    if (vk >= VK_F1 && vk <= VK_F24) { snprintf(o, 12, "F%d", vk - VK_F1 + 1); return o; }
    const UINT ch = MapVirtualKeyA((UINT)vk, MAPVK_VK_TO_CHAR) & 0x7FFF;
    if (ch > 32 && ch < 127) snprintf(o, 12, "%c", (char)ch); else snprintf(o, 12, "KEY %d", vk);
    return o;
}

void lair_key_glyph(int vk, int w, int h, std::vector<uint8_t>* rgba)
{
    Canvas c(w, h, *rgba); const float a = (float)w / h;
    if (vk < 0 || vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON) {                                                /* a mouse, the button lit */
        c.fill(BLACK, [](float x, float y) { return box(x, y, .32f, .46f, .28f); });
        c.fill(WHITE, [](float x, float y) { return box(x, y, .30f, .44f, .26f); });
        c.fill(BLACK, [](float x, float y) { return box(x, y, .265f, .405f, .225f); });
        if (vk < 0) ; else if (vk == VK_MBUTTON) c.fill(WHITE, [](float x, float y) { return box(x, y + .21f, .05f, .11f, .04f); });
        else { const float s = vk == VK_LBUTTON ? -1.0f : 1.0f;
            c.fill(WHITE, [=](float x, float y) { return fmaxf(fmaxf(box(x, y, .265f, .405f, .225f), y + .06f), -(x * s) + .02f); }); }
        c.fill(WHITE, [](float x, float y) { return box(x, y + .04f, .28f, .014f, 0); });
        return;
    }
    const float hw = a * .5f - .03f, hh = a < 1 ? a * .47f : .44f;
    c.fill(BLACK, [=](float x, float y) { return box(x, y, hw + .02f, hh + .02f, .10f); });
    c.fill(WHITE, [=](float x, float y) { return box(x, y, hw, hh, .09f); });
    c.fill(BLACK, [=](float x, float y) { return box(x, y + .02f, hw - .035f, hh - .05f, .06f); });
    std::wstring t; for (const char* s = lair_key_name(vk); *s; s++) t += (wchar_t)*s;
    if (t == L"LEFT") t = L"\u2190"; else if (t == L"RIGHT") t = L"\u2192"; else if (t == L"UP") t = L"\u2191"; else if (t == L"DOWN") t = L"\u2193";
    c.text(t.c_str(), 0, -.02f, t.size() == 1 ? hh * 1.05f : hh * .8f, hw * 1.7f, WHITE);
}
