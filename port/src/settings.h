/* The player's settings: whole numbers with a name, kept in Lair.ini. One table (settings.cpp) is the file's format, the
 * limits, the defaults and the text of the PC settings menu. */
#pragma once

enum LairSetting {
    /* display */
    S_DISPLAY, S_WINDOW, S_RESOLUTION, S_FPS, S_VSYNC, S_ASPECT, S_HDR, S_HDR_WHITE,
    /* graphics */
    S_AA, S_SHARPNESS, S_ANISO, S_SHADOWS, S_MOTION_BLUR, S_DOF, S_BLOOM, S_FOV,
    /* camera and flight */
    S_CAMERA, S_CONTROLS,                                  /* 0 the original's, 1 enhanced */
    S_LOOK_SPEED, S_LOOK_DIST, S_LOOK_BACK, S_INVERT_LOOK, S_TURN_SPEED, S_INVERT_FLY, S_AUTO_LEVEL, S_MOUSE_STEER,
    S_LOCK_MODE, S_LOCK_VIEW, S_LOCK_STEER, S_SHAKE,
    /* controls */
    S_RUMBLE, S_DEADZONE, S_CURVE, S_MOUSE_SPEED,
    /* sound and system */
    S_VOLUME, S_MUTE_BACK, S_PAUSE_BACK, S_SKIP_INTRO, S_SHOW_FPS,
    S_COUNT
};
extern int lair_set[S_COUNT];

struct SettingDef {
    const char* key; int def, lo, hi, step;
    const char* label; const char* help;
    const char* const* names;      /* a word for each value from lo on; null: a number */
    const char* unit;              /* printf format of a number */
};
extern const SettingDef lair_setting_defs[S_COUNT];

/* Which pad button and which two keys do the work of each button (host_input.h's H_* bit numbers, then the left
 * stick's four directions, which only keys can be put on). */
enum { B_PAD = 16, B_FORWARD = 16, B_BACKWARD, B_LEFT, B_RIGHT, B_COUNT };
extern int lair_pad[B_PAD], lair_key[B_COUNT][2];
extern const char* const lair_button_names[B_COUNT];

void lair_settings_load(void);
void lair_settings_save(void);
void lair_setting_put(int id, int value);     /* clamps, applies and saves */
void lair_settings_startup(void);             /* before the renderer starts: tells it what the file says */
void lair_settings_follow_screen(void);       /* once per shown frame: "Match the Screen" after a move to another one */
void lair_buttons_default(void);

int  lair_fps_limit(void);                    /* frames a second the game may draw; 0 = no limit, 30 = the console's pace */
