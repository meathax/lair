/* The window of the first start: it takes the game from the player's own disc and does nothing else. Once the game is
 * there it never comes up again; the program just starts the game. Import.cpp does the work, on a thread of its own. */
#include "launcher.h"
#include "import.h"
#include <windows.h>
#include <windowsx.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dwrite_1.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <functional>
#include <mutex>
#include <thread>
#include <math.h>
#include <stdio.h>
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
enum { W = 960, H = 540, LEFT = 64, TEXT_W = 410 };                 /* in units of 1/96 inch, whatever the screen's scaling */
enum Page { P_CHOOSE, P_CHECK, P_PROGRAM, P_COPY, P_ERROR, P_DONE };

static const D2D1_COLOR_F GOLD = { 1, .80f, .42f, 1 }, PALE = { .93f, .88f, .80f, 1 }, DIM = { .68f, .62f, .53f, 1 };
static D2D1_COLOR_F fade(D2D1_COLOR_F c, float a) { c.a *= a; return c; }

struct Button { std::wstring text; D2D1_RECT_F r; std::function<void()> act; };

struct Launcher {
    HWND wnd = NULL; float scale = 1; fs::path data; bool closing = false;
    std::atomic<int> page{P_CHOOSE}; std::mutex lock; std::string why;                /* (why: the thread's word for the player) */
    ImportDisc disc; ImportProgress progress; std::thread work;
    int focus = -1, hot = -1, down = -1; std::vector<Button> buttons; int buttons_of = -1;
    double t = 0, copy_from = 0; float shown = 0;

    ComPtr<ID2D1Factory1> d2d; ComPtr<IDWriteFactory> dw; ComPtr<ID2D1DeviceContext> rt; ComPtr<IDXGISwapChain1> swap; bool idle = false;
    ComPtr<ID2D1Bitmap> back; ComPtr<ID2D1SolidColorBrush> ink; ComPtr<ID2D1LinearGradientBrush> dark, gold, bar; ComPtr<ID2D1RadialGradientBrush> glow;
    ComPtr<IDWriteTextFormat> title, body, label, note; ComPtr<ITaskbarList3> task;

    /* ---- the work ---- */
    void set(Page p, const std::string& s = "") { { std::lock_guard<std::mutex> l(lock); why = s; } page = p; }
    void start(const fs::path& source, const fs::path& helper)
    {
        if (work.joinable()) work.join();
        page = P_CHECK; progress.done = 0; progress.total = 0; progress.cancel = false;
        work = std::thread([this, source, helper] {
            SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);                /* the PC must not go to sleep over it */
            std::string s; bool ask = false;
            if (!source.empty() && (!import_open(source, &disc, &s) || !import_whole(disc, &s))) return set(P_ERROR, s);
            if (!import_program(data, disc, helper, &ask, &s, &progress.cancel)) return set(ask ? P_PROGRAM : P_ERROR, s);
            if (progress.cancel) return set(P_CHOOSE);
            set(P_COPY);
            if (!import_files(data, disc, &progress, &s)) return set(s.empty() ? P_CHOOSE : P_ERROR, s);
            set(P_DONE);
        });
    }
    void ask_path(bool folder, const wchar_t* what, const COMDLG_FILTERSPEC* types, UINT n, const std::function<void(const fs::path&)>& then)
    {
        ComPtr<IFileOpenDialog> d; DWORD o = 0; ComPtr<IShellItem> item; PWSTR p = NULL;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
        d->GetOptions(&o); d->SetOptions(o | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST)); d->SetTitle(what); if (n) d->SetFileTypes(n, types);
        if (d->Show(wnd) != S_OK || FAILED(d->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) return;
        const fs::path path = p; CoTaskMemFree(p); then(path);
    }
    void choose_image() { static const COMDLG_FILTERSPEC t[] = { { L"Disc image", L"*.iso;*.img;*.bin" }, { L"All files", L"*.*" } }; ask_path(false, L"Choose the image of your Lair disc", t, 2, [this](const fs::path& p) { start(p, {}); }); }
    void choose_folder() { ask_path(true, L"Choose the folder with the disc's files (it holds PS3_GAME)", NULL, 0, [this](const fs::path& p) { start(p, {}); }); }
    void choose_program() { static const COMDLG_FILTERSPEC t[] = { { L"RPCS3 or the opened program", L"rpcs3.exe;*.elf" }, { L"All files", L"*.*" } }; ask_path(false, L"Choose rpcs3.exe or EBOOT.elf", t, 2, [this](const fs::path& p) { start({}, p); }); }

    /* ---- the picture ---- */
    ComPtr<IDWriteTextFormat> font(float size, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT a)
    { ComPtr<IDWriteTextFormat> f; dw->CreateTextFormat(L"Palatino Linotype", NULL, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f); if (f) f->SetTextAlignment(a); return f; }
    bool init()
    {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &d2d)) || FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &dw))) return false;
        title = font(104, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING); body = font(18.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
        label = font(18, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER); note = font(14.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
        if (!title || !body || !label || !note) return false;
        label->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        CoCreateInstance(CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&task));
        return true;
    }
    template <size_t N> ComPtr<ID2D1GradientStopCollection> stops(const D2D1_GRADIENT_STOP (&s)[N]) { ComPtr<ID2D1GradientStopCollection> c; rt->CreateGradientStopCollection(s, (UINT32)N, &c); return c; }
    bool surface()                                                   /* the window's picture, at its present size */
    {
        ComPtr<IDXGISurface> f; ComPtr<ID2D1Bitmap1> b; if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&f)))) return false;
        if (FAILED(rt->CreateBitmapFromDxgiSurface(f.Get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96 * scale, 96 * scale), &b))) return false;
        rt->SetTarget(b.Get()); rt->SetDpi(96 * scale, 96 * scale); return true;
    }
    bool target()
    {
        if (rt) return true;
        ComPtr<ID3D11Device> d3d; ComPtr<IDXGIDevice1> dxgi; ComPtr<IDXGIAdapter> card; ComPtr<IDXGIFactory2> fac; ComPtr<ID2D1Device> dev;
        for (D3D_DRIVER_TYPE k : { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP }) if (SUCCEEDED(D3D11CreateDevice(NULL, k, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &d3d, NULL, NULL))) break;
        DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (!d3d || FAILED(d3d.As(&dxgi)) || FAILED(dxgi->GetAdapter(&card)) || FAILED(card->GetParent(IID_PPV_ARGS(&fac))) || FAILED(d2d->CreateDevice(dxgi.Get(), &dev)) || FAILED(dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &rt)) ||
            FAILED(fac->CreateSwapChainForHwnd(d3d.Get(), wnd, &sd, NULL, NULL, &swap)) || !surface()) { rt.Reset(); swap.Reset(); return false; }
        fac->MakeWindowAssociation(wnd, DXGI_MWA_NO_ALT_ENTER); rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        rt->CreateSolidColorBrush(GOLD, &ink);
        rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ 0, 0 }, { W * .66f, 0 }), stops({ { 0, { .02f, .012f, .01f, .90f } }, { .55f, { .02f, .012f, .01f, .74f } }, { 1, { .02f, .012f, .01f, 0 } } }).Get(), &dark);
        rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ 0, 74 }, { 0, 170 }), stops({ { 0, { 1, .93f, .74f, 1 } }, { .5f, { .98f, .68f, .26f, 1 } }, { 1, { .62f, .24f, .07f, 1 } } }).Get(), &gold);
        rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ LEFT, 0 }, { LEFT + TEXT_W, 0 }), stops({ { 0, { .70f, .16f, .03f, 1 } }, { .7f, { 1, .52f, .10f, 1 } }, { 1, { 1, .86f, .42f, 1 } } }).Get(), &bar);
        rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({ 0, 0 }, { 0, 0 }, 1, 1), stops({ { 0, { 1, .80f, .42f, 1 } }, { .18f, { 1, .52f, .16f, .55f } }, { .5f, { 1, .30f, .05f, .14f } }, { 1, { 1, .2f, 0, 0 } } }).Get(), &glow);
        ComPtr<IWICImagingFactory> wic; ComPtr<IWICStream> st; ComPtr<IWICBitmapDecoder> dec; ComPtr<IWICBitmapFrameDecode> fr; ComPtr<IWICFormatConverter> cv;
        const HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(300), MAKEINTRESOURCEW(10)); const HGLOBAL g = r ? LoadResource(NULL, r) : NULL;
        if (g && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) && SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)LockResource(g), SizeofResource(NULL, r))) &&
            SUCCEEDED(wic->CreateDecoderFromStream(st.Get(), NULL, WICDecodeMetadataCacheOnLoad, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
            SUCCEEDED(cv->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom))) rt->CreateBitmapFromWicBitmap(cv.Get(), NULL, &back);
        return ink && dark && gold && bar && glow;
    }
    float text(const std::wstring& s, IDWriteTextFormat* f, float x, float y, float w, ID2D1Brush* b, float spacing = 0, bool shadow = true)
    {
        ComPtr<IDWriteTextLayout> l; if (s.empty() || FAILED(dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, w, 400, &l))) return 0;
        if (ComPtr<IDWriteTextLayout1> l1; spacing && SUCCEEDED(l.As(&l1))) l1->SetCharacterSpacing(0, spacing, 0, { 0, (UINT32)s.size() });
        if (shadow) { ink->SetColor({ 0, 0, 0, .75f }); rt->DrawTextLayout({ x + 1.5f, y + 2 }, l.Get(), ink.Get()); }
        if (b == ink.Get()) ink->SetColor(pen);
        rt->DrawTextLayout({ x, y }, l.Get(), b); DWRITE_TEXT_METRICS m = {}; l->GetMetrics(&m); return m.height;
    }
    D2D1_COLOR_F pen = PALE;
    float write(const std::wstring& s, IDWriteTextFormat* f, float x, float y, float w, D2D1_COLOR_F c) { pen = c; return text(s, f, x, y, w, ink.Get()); }
    void spark(float x, float y, float r, float a) { glow->SetTransform(D2D1::Matrix3x2F::Scale(r, r) * D2D1::Matrix3x2F::Translation(x, y)); glow->SetOpacity(a); rt->FillEllipse({ { x, y }, r, r }, glow.Get()); }

    void lay_out(int p)                                              /* the buttons of a page */
    {
        if (p == buttons_of) return;
        buttons_of = p; buttons.clear(); focus = hot = down = -1; const float y = 372, h = 46;
        const auto add = [&](const wchar_t* s, float x, float w, std::function<void()> f) { buttons.push_back({ s, { x, y, x + w, y + h }, f }); };
        if (p == P_CHOOSE) { add(L"Disc image", LEFT, 196, [this] { choose_image(); }); add(L"Folder", LEFT + 214, 196, [this] { choose_folder(); }); }
        else if (p == P_PROGRAM) { add(L"Choose file", LEFT, 196, [this] { choose_program(); }); add(L"Back", LEFT + 214, 196, [this] { set(P_CHOOSE); }); }
        else if (p == P_COPY) add(L"Cancel", LEFT, 196, [this] { progress.cancel = true; });
        else if (p == P_ERROR) add(L"Back", LEFT, 196, [this] { set(P_CHOOSE); });
        if (p == P_COPY) copy_from = t;
    }
    void draw()
    {
        if (!target()) return;
        const int p = page; lay_out(p);
        rt->BeginDraw(); rt->SetTransform(D2D1::IdentityMatrix()); rt->Clear({ .02f, .012f, .01f, 1 });
        /* the eye, breathing a little */
        const float k = 1.035f + .008f * sinf((float)t * .31f), cx = 755, cy = 262;
        rt->SetTransform(D2D1::Matrix3x2F::Scale(k, k, { cx, cy }));
        if (back) rt->DrawBitmap(back.Get(), { 0, 0, (float)W, (float)H }, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        spark(cx, cy, 330, .20f + .07f * sinf((float)t * .9f));
        rt->SetTransform(D2D1::IdentityMatrix());
        rt->FillRectangle({ 0, 0, (float)W, (float)H }, dark.Get());
        for (int i = 0; i < 46; i++) {                               /* embers: each one's place follows from the time alone */
            const float a = i * 2.399963f, v = 16 + 23 * (.5f + .5f * sinf(a * 5.1f)), way = (float)fmod(t * v + i * 71.3, (double)H + 60), u = way / (H + 60);
            const float x = (float)fmod(i * 137.51 + 40, W + 80.0) - 40 + 26 * u * sinf(a) + 9 * sinf((float)t * (.6f + .3f * sinf(a * 3)) + a * 7), y = H + 30 - way;
            const float flick = .72f + .28f * sinf((float)t * (3 + 2 * sinf(a * 2)) + a * 11), life = u < .12f ? u / .12f : (1 - u) / .88f;
            spark(x, y, 5 + 7 * (.5f + .5f * sinf(a * 9)), .85f * life * flick);
        }
        text(L"LAIR", title.Get(), LEFT - 6, 52, 500, gold.Get(), 13);
        ink->SetColor(fade(GOLD, .55f)); rt->FillRectangle({ LEFT, 190, LEFT + TEXT_W, 191 }, ink.Get());

        std::wstring s; { std::lock_guard<std::mutex> l(lock); s.assign(why.begin(), why.end()); if (!why.empty()) { s.resize(why.size() + 1); s.resize(MultiByteToWideChar(CP_UTF8, 0, why.data(), (int)why.size(), s.data(), (int)s.size())); } }
        if (p == P_CHOOSE) {
            write(L"Choose your copy of Lair for the PlayStation\u00A03. The game is set up from it once and then simply starts.", body.Get(), LEFT, 214, TEXT_W, PALE);
            write(L"Or drop it on this window. American edition, BCUS98112. About 25\u00A0GB of free space are needed.", note.Get(), LEFT, 440, TEXT_W, DIM);
        } else if (p == P_CHECK) {
            write(L"Looking at the disc\u2026", body.Get(), LEFT, 214, TEXT_W, PALE); const float u = (float)fmod(t * .45, 1.0);
            ink->SetColor(fade(GOLD, .18f)); rt->FillRoundedRectangle({ { LEFT, 330, LEFT + TEXT_W, 335 }, 2.5f, 2.5f }, ink.Get()); spark(LEFT + TEXT_W * u, 332.5f, 26, sinf(u * 3.1416f));
        } else if (p == P_PROGRAM) {
            const float h = write(L"One file on the disc is still locked: the game\u2019s program. The emulator RPCS3 can open it.", body.Get(), LEFT, 214, TEXT_W, PALE);
            write(s.empty() ? L"Choose your rpcs3.exe, or an EBOOT.elf that has already been opened with it." : s, body.Get(), LEFT, 222 + h, TEXT_W, s.empty() ? PALE : GOLD);
            write(L"RPCS3 is only needed for this step.", note.Get(), LEFT, 440, TEXT_W, DIM);
        } else if (p == P_COPY || p == P_DONE) {
            const double total = (double)progress.total, done = (double)progress.done, u = p == P_DONE ? 1 : total > 0 ? done / total : 0, went = t - copy_from; wchar_t b[128];
            shown += ((float)u - shown) * .15f; if (shown > u) shown = (float)u;
            write(p == P_DONE ? L"Ready." : progress.cancel ? L"Stopping\u2026" : L"Copying the game\u2026", body.Get(), LEFT, 214, TEXT_W, PALE);
            swprintf(b, 128, L"%.1f of %.1f GB", done / 1e9, total / 1e9); std::wstring n = b;
            if (p == P_COPY && went > 6 && u > .01 && u < 1) { const double left = went / u * (1 - u); if (left < 75) n += L", less than a minute left"; else { swprintf(b, 128, L", about %.0f minutes left", ceil(left / 60)); n += b; } }
            write(n, note.Get(), LEFT, 344, TEXT_W, DIM);
            ink->SetColor(fade(GOLD, .18f)); rt->FillRoundedRectangle({ { LEFT, 326, LEFT + TEXT_W, 332 }, 3, 3 }, ink.Get());
            if (shown > .004f) { const float x = LEFT + TEXT_W * shown; rt->FillRoundedRectangle({ { LEFT, 326, x, 332 }, 3, 3 }, bar.Get()); if (p == P_COPY) spark(x, 329, 22, .8f + .2f * sinf((float)t * 6)); }
            if (task) task->SetProgressValue(wnd, (ULONGLONG)(u * 1000), 1000);
        } else if (p == P_ERROR) write(s, body.Get(), LEFT, 214, TEXT_W, PALE);
        if (task && p != P_COPY) task->SetProgressState(wnd, p == P_ERROR ? TBPF_ERROR : TBPF_NOPROGRESS);

        for (int i = 0; i < (int)buttons.size(); i++) {
            const Button& b = buttons[i]; const bool on = i == hot || i == focus; const D2D1_ROUNDED_RECT r = { b.r, 3, 3 };
            if (on) spark((b.r.left + b.r.right) / 2, b.r.bottom, 130, .28f);
            ink->SetColor({ .05f, .028f, .018f, .82f }); rt->FillRoundedRectangle(r, ink.Get());
            if (on) { ink->SetColor({ 1, .42f, .08f, i == down ? .34f : .20f }); rt->FillRoundedRectangle(r, ink.Get()); }
            ink->SetColor(fade(GOLD, on ? 1 : .55f)); rt->DrawRoundedRectangle(r, ink.Get(), on ? 1.6f : 1);
            ink->SetColor(on ? D2D1_COLOR_F{ 1, .93f, .76f, 1 } : PALE); rt->DrawText(b.text.c_str(), (UINT32)b.text.size(), label.Get(), b.r, ink.Get());
        }
        for (int i = 0; i < 2; i++) {                                 /* minimise, close */
            const float x = W - 30.f - 40 * (1 - i), y = 26, d = 5.5f; const bool on = hot == 100 + i; ink->SetColor(on ? GOLD : fade(PALE, .7f));
            if (i) { rt->DrawLine({ x - d, y - d }, { x + d, y + d }, ink.Get(), 1.4f); rt->DrawLine({ x - d, y + d }, { x + d, y - d }, ink.Get(), 1.4f); } else rt->DrawLine({ x - d, y + 1 }, { x + d, y + 1 }, ink.Get(), 1.4f);
        }
        const HRESULT hr = rt->EndDraw(), shown_it = SUCCEEDED(hr) ? swap->Present(1, 0) : hr; idle = shown_it == DXGI_STATUS_OCCLUDED;
        if (FAILED(shown_it)) { rt.Reset(); swap.Reset(); back.Reset(); }                /* (the graphics driver started again) */
    }
    int at(float x, float y) const
    {
        if (y < 48 && x > W - 90) return x > W - 50 ? 101 : 100;
        for (int i = 0; i < (int)buttons.size(); i++) if (x >= buttons[i].r.left && x < buttons[i].r.right && y >= buttons[i].r.top && y < buttons[i].r.bottom) return i;
        return -1;
    }
    void press(int i)
    {
        if (i == 100) ShowWindow(wnd, SW_MINIMIZE);
        else if (i == 101) closing = true;
        else if (i >= 0 && i < (int)buttons.size()) { const auto f = buttons[i].act; f(); }
    }
};

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
    Launcher* l = (Launcher*)GetWindowLongPtrW(w, GWLP_USERDATA); if (!l) return DefWindowProcW(w, m, a, b);
    const float x = GET_X_LPARAM(b) / l->scale, y = GET_Y_LPARAM(b) / l->scale;
    switch (m) {
    case WM_NCHITTEST: { POINT p = { GET_X_LPARAM(b), GET_Y_LPARAM(b) }; ScreenToClient(w, &p); return l->at(p.x / l->scale, p.y / l->scale) < 0 ? HTCAPTION : HTCLIENT; }      /* it moves by its picture */
    case WM_NCMOUSEMOVE: l->hot = -1; break;
    case WM_MOUSEMOVE: { l->hot = l->at(x, y); l->focus = -1; TRACKMOUSEEVENT e = { sizeof e, TME_LEAVE, w, 0 }; TrackMouseEvent(&e); return 0; }
    case WM_MOUSELEAVE: l->hot = l->down = -1; return 0;
    case WM_LBUTTONDOWN: l->down = l->at(x, y); return 0;
    case WM_LBUTTONUP: { const int i = l->at(x, y), d = l->down; l->down = -1; if (i == d) l->press(i); return 0; }
    case WM_NCLBUTTONDBLCLK: return 0;
    case WM_KEYDOWN: {
        const int n = (int)l->buttons.size();
        if (n && (a == VK_TAB || a == VK_RIGHT || a == VK_LEFT || a == VK_UP || a == VK_DOWN)) { const int d = a == VK_LEFT || a == VK_UP || (a == VK_TAB && GetKeyState(VK_SHIFT) < 0) ? n - 1 : 1; l->focus = l->focus < 0 ? 0 : (l->focus + d) % n; l->hot = -1; }
        else if (a == VK_RETURN || a == VK_SPACE) l->press(l->focus < 0 && n == 1 ? 0 : l->focus);
        else if (a == VK_ESCAPE) { if (l->page == P_COPY) l->progress.cancel = true; else if (l->page == P_PROGRAM || l->page == P_ERROR) l->set(P_CHOOSE); else l->closing = true; }
        return 0; }
    case WM_DROPFILES: {
        wchar_t p[1024] = L""; DragQueryFileW((HDROP)a, 0, p, 1024); DragFinish((HDROP)a); const int g = l->page; std::wstring e = fs::path(p).extension().wstring();
        if (g == P_CHOOSE || g == P_ERROR) l->start(p, {});
        else if (g == P_PROGRAM) { if (!_wcsicmp(e.c_str(), L".exe") || !_wcsicmp(e.c_str(), L".elf")) l->start({}, p); else l->start(p, {}); }
        return 0; }
    case WM_DPICHANGED: { const RECT* r = (const RECT*)b; l->scale = LOWORD(a) / 96.f; SetWindowPos(w, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE); return 0; }
    case WM_SIZE: if (l->rt && a != SIZE_MINIMIZED) { l->rt->SetTarget(NULL); if (FAILED(l->swap->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0)) || !l->surface()) { l->rt.Reset(); l->swap.Reset(); l->back.Reset(); } } return 0;
    case WM_ERASEBKGND: return 1;
    case WM_CLOSE: l->closing = true; return 0;
    }
    return DefWindowProcW(w, m, a, b);
}

bool lair_launcher(const fs::path& data)
{
    if (import_ready(data)) return true;
    const HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool ready = false; {
        Launcher l; l.data = data; WNDCLASSW c = {}; c.lpfnWndProc = proc; c.hInstance = GetModuleHandleW(NULL); c.hIcon = LoadIconW(c.hInstance, MAKEINTRESOURCEW(101)); c.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); c.lpszClassName = L"LairLauncher"; RegisterClassW(&c);
        POINT at = {}; GetCursorPos(&at); MONITORINFO mi = { sizeof mi }; const HMONITOR mon = MonitorFromPoint(at, MONITOR_DEFAULTTOPRIMARY); GetMonitorInfoW(mon, &mi); const RECT& r = mi.rcWork;
        l.wnd = CreateWindowExW(WS_EX_ACCEPTFILES, c.lpszClassName, L"Lair", WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU, (r.left + r.right) / 2, (r.top + r.bottom) / 2, 16, 16, NULL, NULL, c.hInstance, NULL);
        if (!l.wnd || !l.init()) { MessageBoxW(NULL, L"The setup window could not be opened.", L"Lair", MB_OK | MB_ICONERROR); return false; }
        l.scale = GetDpiForWindow(l.wnd) / 96.f; SetWindowLongPtrW(l.wnd, GWLP_USERDATA, (LONG_PTR)&l);
        const int w = (int)(W * l.scale), h = (int)(H * l.scale), round = 2 /* DWMWCP_ROUND */; DwmSetWindowAttribute(l.wnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof round);
        SetWindowPos(l.wnd, NULL, (r.left + r.right - w) / 2, (r.top + r.bottom - h) / 2, w, h, SWP_NOZORDER);
#ifdef LAIR_DEV
        const bool hidden = getenv("RSX_WINDOW_HIDDEN") != NULL; int said = -1; const double cancel_at = getenv("LAIR_IMPORT_CANCEL") ? atof(getenv("LAIR_IMPORT_CANCEL")) : 0;
#else
        const bool hidden = false;
#endif
        if (!hidden) { ShowWindow(l.wnd, SW_SHOW); SetForegroundWindow(l.wnd); }
#ifdef LAIR_DEV
        if (const wchar_t* s = _wgetenv(L"LAIR_IMPORT")) { const wchar_t* e = _wgetenv(L"LAIR_IMPORT_WITH"); l.start(s, e ? e : L""); }          /* without the dialogs, for tests */
#endif
        LARGE_INTEGER f, t0, now; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); double done_at = 0;
        while (!l.closing) {
            for (MSG m; PeekMessageW(&m, NULL, 0, 0, PM_REMOVE);) { TranslateMessage(&m); DispatchMessageW(&m); }
            QueryPerformanceCounter(&now); l.t = (double)(now.QuadPart - t0.QuadPart) / (double)f.QuadPart;
            if (l.page == P_DONE) { if (!done_at) done_at = l.t; if (l.t - done_at > .9) { ready = true; break; } }
#ifdef LAIR_DEV
            if (hidden) {                                                                  /* a test: what the window would show, in words; it ends where a person would have to choose */
                const int p = l.page; static const char* const name[] = { "choose", "check", "program", "copy", "error", "done" };
                if (p != said) { std::lock_guard<std::mutex> g(l.lock); printf("[launcher] %.1f s %s %s\n", l.t, name[p], l.why.c_str()); fflush(stdout); }
                if (p == P_COPY && cancel_at && l.progress.total && (double)l.progress.done / (double)l.progress.total > cancel_at) l.progress.cancel = true;
                if (l.t > 1 && (p == P_ERROR || p == P_PROGRAM || p == P_CHOOSE)) l.closing = true;
                said = p; Sleep(15); if (p == P_DONE) continue;
            }
#endif
            if (IsIconic(l.wnd)) { MsgWaitForMultipleObjects(0, NULL, FALSE, 200, QS_ALLINPUT); continue; }
            l.draw();                                                                      /* (waits for the screen) */
            if (!l.rt || l.idle) Sleep(15);
        }
        ShowWindow(l.wnd, SW_HIDE); l.progress.cancel = true; if (l.work.joinable()) l.work.join();
        SetWindowLongPtrW(l.wnd, GWLP_USERDATA, 0); DestroyWindow(l.wnd);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return ready;
}
