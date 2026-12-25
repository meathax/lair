/* Numbers that shape the feel of the controls and the camera. In developer builds a file "tune.txt" in the game's working
 * folder ("name value" per line, read twice a second) overrides them while the game runs; in the shipped build
 * TUNE(name, value) is just the value. */
#pragma once
#ifdef LAIR_DEV
float lair_tune(const char* name, float value);
#define TUNE(name, value) lair_tune(name, value)
#else
#define TUNE(name, value) (value)
#endif
