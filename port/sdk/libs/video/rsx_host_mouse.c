/*
 * The presenting window's mouse: raw motion, the wheel, and the cursor's
 * capture. See rsx_host_mouse.h.
 */
#include "rsx_host_mouse.h"

#include <stddef.h>

/* The port's close question (rsx_host_window_on_close); plain data, every platform. */
static int (*volatile s_on_close)(void);
void rsx_host_window_on_close(int (*ask)(void)) { s_on_close = ask; }

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#define MSG_APPLY (WM_APP + 0x2D3)   /* the capture request changed: apply it on the window's thread */

static HWND volatile s_hwnd;
static HWND volatile s_raw_hwnd;
static HANDLE s_raw_thread;
static volatile LONG s_want;       /* the port asked for the cursor */
static volatile LONG s_held;       /* and has it: the window is in front */
static volatile LONG s_dx, s_dy, s_wheel;
static volatile LONG s_hide;       /* no pointer over the window, but free to leave it */
static volatile LONG s_escape_closes = 1;
static volatile LONG s_frame_click;   /* the window's frame (its title bar) is held */
static volatile LONG s_modal;         /* Windows' own loop: the window moved or sized, its menu open */

/* A mouse button down (the buttons as they are, swapped or not). */
static int button_down(void)
{
    return ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) != 0;
}

/* On the window's thread: take the cursor or give it back. Not while the
 * player has the window's frame in hand -- held inside the window, the
 * pointer would pull the window after it as it is dragged, down without end
 * -- nor while the click that brought the window in front is still down: it
 * is taken when that button is let go. (SDL waits the same way: its
 * in_title_click, in_modal_loop and focus_click_pending.) */
static void mouse_apply(HWND hwnd)
{
    const int may = s_want && GetForegroundWindow() == hwnd && !IsIconic(hwnd) && !s_frame_click && !s_modal;
    const int hold = may && (s_held || !button_down());
    if (hold) {
        RECT rc;
        POINT tl, br;
        GetClientRect(hwnd, &rc);
        tl.x = rc.left; tl.y = rc.top; br.x = rc.right; br.y = rc.bottom;
        ClientToScreen(hwnd, &tl);
        ClientToScreen(hwnd, &br);
        rc.left = tl.x; rc.top = tl.y; rc.right = br.x; rc.bottom = br.y;
        ClipCursor(&rc);
        SetCursor(NULL);
        if (!s_held) {   /* what the mouse did while it was someone else's is not ours */
            InterlockedExchange(&s_dx, 0);
            InterlockedExchange(&s_dy, 0);
            InterlockedExchange(&s_wheel, 0);
        }
        InterlockedExchange(&s_held, 1);
    } else {
        const LONG was_held = InterlockedExchange(&s_held, 0);
        if (was_held) ClipCursor(NULL);
        if (GetForegroundWindow() == hwnd && !IsIconic(hwnd)) {
            POINT pt; RECT rc;
            if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) && GetClientRect(hwnd, &rc) && PtInRect(&rc, pt))
                SetCursor(s_hide ? NULL : LoadCursor(NULL, IDC_ARROW));
        }
    }
}

void rsx_host_mouse_hide(int on)
{
    const LONG v = on ? 1 : 0;
    if (InterlockedExchange(&s_hide, v) == v) return;
    HWND w = (HWND)InterlockedCompareExchangePointer((PVOID volatile*)&s_hwnd, NULL, NULL);
    if (w) PostMessageA(w, MSG_APPLY, 0, 0);
}

/* Count one event of the mouse. 1 when a button was let go while the cursor
 * is asked for and not held: mouse_apply may take it now (the click that
 * brought the window in front, wherever the pointer is). */
static int raw_input(HRAWINPUT h)
{
    RAWINPUT ri;
    UINT size = sizeof ri;
    if (!s_held && !s_want) return 0;
    if (GetRawInputData(h, RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) == (UINT)-1 ||
        ri.header.dwType != RIM_TYPEMOUSE) return 0;
    if (!s_held)
        return (ri.data.mouse.usButtonFlags &
                (RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_MIDDLE_BUTTON_UP)) != 0;
    if (!(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
        InterlockedExchangeAdd(&s_dx, ri.data.mouse.lLastX);
        InterlockedExchangeAdd(&s_dy, ri.data.mouse.lLastY);
    }
    if (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL)
        InterlockedExchangeAdd(&s_wheel, (SHORT)ri.data.mouse.usButtonData);
    return 0;
}

static int raw_register(HWND target, DWORD flags)
{
    RAWINPUTDEVICE rid;
    rid.usUsagePage = 0x01;   /* generic desktop */
    rid.usUsage = 0x02;       /* mouse */
    rid.dwFlags = flags;
    rid.hwndTarget = target;
    return RegisterRawInputDevices(&rid, 1, sizeof rid) != 0;
}

/* The motion is counted on a thread of its own. The window's takes its
 * messages between two frames of drawing: what the mouse did meanwhile
 * reached the port late, and unevenly when frames are heavy. The cursor,
 * the clip and s_held stay the window's thread's. */
static int s_raw;   /* the thread has the mouse */
static LRESULT CALLBACK raw_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INPUT && raw_input((HRAWINPUT)lp)) {
        HWND w = (HWND)InterlockedCompareExchangePointer((PVOID volatile*)&s_hwnd, NULL, NULL);
        if (w) PostMessageA(w, MSG_APPLY, 0, 0);
    }
    return DefWindowProcA(hwnd, msg, wp, lp);   /* (a WM_INPUT's cleanup too) */
}
static DWORD WINAPI raw_thread(LPVOID ready)
{
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = raw_wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "ps3recomp_raw_mouse";
    RegisterClassA(&wc);
    const HWND w = CreateWindowExA(0, wc.lpszClassName, "", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    /* INPUTSINK: this window is never in front. Only what comes while the
     * cursor is held is counted. */
    const int ok = w && raw_register(w, RIDEV_INPUTSINK);
    s_raw = ok;
    if (ok) InterlockedExchangePointer((PVOID volatile*)&s_raw_hwnd, w);
    SetEvent((HANDLE)ready);
    if (!ok) { if (w) DestroyWindow(w); return 0; }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) DispatchMessageA(&m);
    InterlockedExchangePointer((PVOID volatile*)&s_raw_hwnd, NULL);
    DestroyWindow(w);
    return 0;
}

void rsx_host_mouse_attach(void* hwnd)
{
    InterlockedExchangePointer((PVOID volatile*)&s_hwnd, hwnd);
    if (!s_raw) {
        HANDLE ready = CreateEventA(NULL, TRUE, FALSE, NULL);
        HANDLE t = ready ? CreateThread(NULL, 0, raw_thread, ready, 0, NULL) : NULL;
        if (t) {
            WaitForSingleObject(ready, INFINITE);
            if (s_raw) s_raw_thread = t; else CloseHandle(t);
        }
        if (ready) CloseHandle(ready);
        if (!s_raw) raw_register((HWND)hwnd, 0);   /* to the window itself, then (WM_INPUT below) */
    }
    mouse_apply((HWND)hwnd);
}

void rsx_host_mouse_detach(void)
{
    InterlockedExchangePointer((PVOID volatile*)&s_hwnd, NULL);
    if (s_held) { ClipCursor(NULL); InterlockedExchange(&s_held, 0); }
    HWND rw = (HWND)InterlockedExchangePointer((PVOID volatile*)&s_raw_hwnd, NULL);
    if (rw) PostMessageA(rw, WM_QUIT, 0, 0);
    if (s_raw_thread) {
        WaitForSingleObject(s_raw_thread, 2000);
        CloseHandle(s_raw_thread);
        s_raw_thread = NULL;
    }
    s_raw = 0;
}

int rsx_host_mouse_message(void* hwnd_, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{
    HWND hwnd = (HWND)hwnd_;
    switch (msg) {
    case WM_INPUT:
        if (raw_input((HRAWINPUT)lp)) mouse_apply(hwnd);
        return 0;   /* DefWindowProc still has its cleanup to do */
    case WM_SETCURSOR:
        if ((s_held || s_hide) && LOWORD(lp) == HTCLIENT) {
            SetCursor(NULL);
            *result = TRUE;
            return 1;
        }
        return 0;
    case WM_NCLBUTTONDOWN:   /* the frame: Windows takes the mouse until it is let go */
        InterlockedExchange(&s_frame_click, 1);
        mouse_apply(hwnd);
        return 0;
    case WM_CAPTURECHANGED:
        InterlockedExchange(&s_frame_click, 0);
        mouse_apply(hwnd);
        return 0;
    case WM_ENTERSIZEMOVE:
    case WM_ENTERMENULOOP:
        InterlockedExchange(&s_modal, 1);
        mouse_apply(hwnd);
        return 0;
    case WM_EXITSIZEMOVE:
    case WM_EXITMENULOOP:
        InterlockedExchange(&s_modal, 0);
        InterlockedExchange(&s_frame_click, 0);
        mouse_apply(hwnd);
        return 0;
    case WM_MOUSEWHEEL:
        if (!s_held) InterlockedExchangeAdd(&s_wheel, GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    case WM_ACTIVATE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_MOVE:
    case WM_SIZE:
        mouse_apply(hwnd);
        return 0;
    case MSG_APPLY:
        mouse_apply(hwnd);
        *result = 0;
        return 1;
    case WM_CLOSE: {   /* a port that asks first keeps the window: see rsx_host_window_on_close */
        int (*ask)(void) = s_on_close;
        if (ask && ask()) { *result = 0; return 1; }
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && !s_escape_closes) {
            *result = 0;
            return 1;
        }
        if (wp == VK_ESCAPE && !(lp & (1 << 30))) {   /* a fresh press, not the key's auto-repeat */
            int (*ask)(void) = s_on_close;
            if (ask && ask()) { *result = 0; return 1; }
        }
        return 0;
    default:
        return 0;
    }
}

void rsx_host_mouse_capture(int on)
{
    if (InterlockedExchange(&s_want, on ? 1 : 0) == (on ? 1 : 0)) return;
    HWND w = (HWND)InterlockedCompareExchangePointer((PVOID volatile*)&s_hwnd, NULL, NULL);
    if (w) PostMessageA(w, MSG_APPLY, 0, 0);
}

int rsx_host_mouse_captured(void) { return (int)s_held; }

void rsx_host_mouse_take_motion(int* dx, int* dy)
{
    *dx = (int)InterlockedExchange(&s_dx, 0);
    *dy = (int)InterlockedExchange(&s_dy, 0);
}

int rsx_host_mouse_take_wheel(void)
{
    /* In WHEEL_DELTAs of a notch: a wheel that reports finer steps adds up to one. */
    const LONG units = InterlockedExchange(&s_wheel, 0);
    const LONG notches = units / WHEEL_DELTA;
    if (units - notches * WHEEL_DELTA) InterlockedExchangeAdd(&s_wheel, units - notches * WHEEL_DELTA);
    return (int)notches;
}

void rsx_host_window_escape_closes(int on) { InterlockedExchange(&s_escape_closes, on ? 1 : 0); }

#elif defined(__APPLE__)

/* The Metal backend's window: rsx_metal_backend.m has these. */

#elif defined(__linux__) && defined(PS3RECOMP_VULKAN_ENGINE_SDL)

/* The Vulkan engine's SDL window: rsx_vulkan_engine.c has these. */

#else

void rsx_host_mouse_capture(int on) { (void)on; }
void rsx_host_mouse_hide(int on) { (void)on; }
int rsx_host_mouse_captured(void) { return 0; }
void rsx_host_mouse_take_motion(int* dx, int* dy) { *dx = 0; *dy = 0; }
int rsx_host_mouse_take_wheel(void) { return 0; }
void rsx_host_window_escape_closes(int on) { (void)on; }
void rsx_host_mouse_attach(void* hwnd) { (void)hwnd; }
void rsx_host_mouse_detach(void) {}
int rsx_host_mouse_message(void* hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* result)
{
    (void)hwnd; (void)msg; (void)wp; (void)lp; (void)result;
    return 0;
}

#endif
