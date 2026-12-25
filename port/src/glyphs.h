/* Pictures of buttons and keys, drawn by the port in the style of the game's own (a white hexagon around a black disc). */
#pragma once
#include <stdint.h>
#include <vector>

enum Glyph { G_A, G_B, G_X, G_Y, G_LB, G_RB, G_VIEW, G_MENU, G_L3, G_R3, G_UP, G_DOWN, G_LEFT, G_RIGHT, G_LT, G_RT,     /* in the order of H_* */
             G_LS, G_RS, G_DPAD, G_PLUS, G_COUNT };

/* Fills a w x h RGBA picture. key: a Windows key code (or mouse button; -1 the mouse itself) instead of a pad button. */
void lair_glyph(int g, int w, int h, std::vector<uint8_t>* rgba);
void lair_key_glyph(int vk, int w, int h, std::vector<uint8_t>* rgba);
const char* lair_key_name(int vk);              /* "SPACE", "Q" ... */
float lair_glyph_shape(int g);                  /* width / height that suits it */
