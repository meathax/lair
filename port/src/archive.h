/* The game's resource archive (USRDIR/data/shipRes.dat), read from the player's own game files: the menu uses the game's
 * own art. Any host thread. */
#pragma once
#include <stdint.h>
#include <vector>

struct Picture { int w = 0, h = 0; std::vector<uint8_t> rgba; };

bool lair_archive_valid(const wchar_t* path);                     /* index and file bounds only */
bool lair_res(const char* name, std::vector<uint8_t>* out);        /* unpacked */
bool lair_picture(const char* name, Picture* out);                 /* the first level of <name>.tex as RGBA */
