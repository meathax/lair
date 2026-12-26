/* The port's own layer over the game's picture: PC SETTINGS, questions and the frame counter. It draws and reads the
 * player's devices once per shown frame, on the thread that presents. */
#pragma once
#include <stdint.h>

void lair_ui_start(void);
void lair_pc_menu(bool from_game_menu);       /* opens PC SETTINGS; any thread */
void lair_quit_question(void);                /* "Quit to Windows?"; any thread */
void lair_ui_background(bool pad_lost);       /* called all the time by the input thread, also while nothing is drawn */
extern volatile long lair_ui_open;            /* something of ours is up: the game sees a pad nobody touches */

/* input.cpp: presses buttons for the game (the console's bits), whatever the player holds. */
void lair_press(uint32_t bits, int ms);
enum : uint32_t { PS_CIRCLE = 0x800, PS_CROSS = 0x1000, PS_START = 0x8000 };
