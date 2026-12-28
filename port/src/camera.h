#pragma once
#include <stdint.h>
bool lair_camera_free(void);                       /* our camera is in charge: the right stick and the mouse are its own */
void lair_camera_recentre(void);
void lair_camera_jolt(float angle);                  /* a hit: the view shakes for a third of a second, by that much (radians) at first */
unsigned long long lair_ms(void);                      /* a clock that runs with the flight: a frame counts for no more than 100 ms, however long the game stalls */
float lair_camera_brake(void);                       /* locked on: how much the dragon brakes by itself */
bool lair_camera_steer(float* turn, float* pitch); /* mouse flight: the push of the stick that brings the dragon to where the player looks */
bool lair_camera_steers(void);
float lair_camera_bank(void);
void lair_camera_bounds(float& width, float& height); /* projected half extents at unit depth */
uint32_t lair_camera_objective();                  /* the node explicitly sought with R3, while in view */
void lair_camera_approach(float strength);         /* ease off bank and prediction as the path closes */
bool lair_camera_view(float at[3], float ahead[3]);  /* the view of the last frame, while it is ours */
uint32_t lair_flight_controller(void);             /* the player's, 0 when not in flight */
void lair_flight_seen(uint32_t controller);        /* flight.cpp: the player's flight controller steered this frame */
void lair_flight_hurt(uint32_t controller);        /* rumble.cpp: what the player feels of the hits in this frame */
/* input.cpp: what the player (or the mouse, or the lock-on steering) wants, before any easing or limit changes the numbers. */
struct LairStick { bool turn, pitch; float dive; };        /* is the axis in use; how hard the player pushes the nose down, 0..1 */
extern LairStick lair_stick;
