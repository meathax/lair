/* The player's own devices as one Xbox-style controller. host_input.cpp reads them, input.cpp turns them into the game's
 * actions, the PC settings menu navigates with them. */
#pragma once
#include <stdint.h>

enum : uint32_t {
    H_A = 1, H_B = 2, H_X = 4, H_Y = 8, H_LB = 0x10, H_RB = 0x20, H_VIEW = 0x40, H_MENU = 0x80, H_L3 = 0x100, H_R3 = 0x200,
    H_UP = 0x400, H_DOWN = 0x800, H_LEFT = 0x1000, H_RIGHT = 0x2000, H_LT = 0x4000, H_RT = 0x8000,   /* triggers past half */
    H_F1 = 0x10000,                                             /* keyboard: PC settings */
    H_BITS = 17
};
enum { HK_KEYBOARD, HK_XBOX, HK_PLAYSTATION, HK_NINTENDO, HK_OTHER };
/* What a menu wants, from the pad's own buttons or fixed keys, whatever the player has put on them for the game. */
enum { U_UP, U_DOWN, U_LEFT, U_RIGHT, U_OK, U_BACK, U_RESET, U_PREV, U_NEXT, U_TOGGLE, U_COUNT };

struct HostPad {
    uint32_t held;                 /* H_* held now */
    float lx, ly, rx, ry;          /* -1..1, up is negative; dead zone and curve already applied */
    float lt, rt;                  /* 0..1 */
    float mx, my;                  /* mouse look since the last read, in stick units x seconds */
    int   kind;                    /* HK_*: the device touched last */
    uint8_t presses[H_BITS];       /* how often each button went down: a tap between two reads is not lost */
    uint32_t ui; uint8_t ui_presses[U_COUNT];      /* the same for a menu, bit 1 << U_* */
    bool menu_input;               /* still using the menu or releasing its buttons */
};

void lair_host_input_start(void);
void lair_host_input_stop(void);                   /* the game ends: gives Windows its Sticky Keys shortcut back, for good. By itself at a normal exit; takes no lock */
void lair_host_pad(HostPad* out);                  /* any thread; takes the mouse movement */
void lair_host_mouse(float* dx, float* dy);        /* takes the mouse movement up to this moment */
void lair_host_pad_peek(HostPad* out);             /* leaves it */
void lair_host_rumble(int small_on, int large);    /* as the console's two motors: on/off and 0..255 */
/* One short shake that dies away: the heavy and the light motor 0..1, how long in ms. Any thread, once per event, not every
 * frame. Pulses at the same time do not add up, the stronger is felt. Nothing in a menu, when paused, in the background or
 * with keyboard and mouse. */
void lair_host_rumble_pulse(float low, float high, int ms);
/* Choosing a new button or key: after _capture(true) the next one pressed is kept (0..15 a pad button, the bit number of
 * its H_*; 0x100 + a Windows key code otherwise); -1 until then. */
void lair_host_capture(bool on);
int  lair_host_captured(void);
bool lair_host_focused(void);                      /* our window is in front */
/* A scripted device for the developer's test driver: LAIR_HOST_FILE names it (see scripts/play.py). */
