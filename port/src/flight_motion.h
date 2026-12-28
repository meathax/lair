#pragma once
#include <math.h>
#include <stdint.h>

struct V3 { float x, y, z; };
static inline V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static inline V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static inline V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
static inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline float len(V3 a) { return sqrtf(dot(a, a)); }
static inline float ramp(float x) { x = fminf(1, fmaxf(0, x)); return x * x * (3 - 2 * x); }

float lair_sweep(const struct ppu_context* ctx, uint32_t ctl, V3 from, V3 dir, float want, float radius,
                 V3* normal = nullptr, uint32_t flight_filter = 0);
uint32_t lair_flight_filter();

/* Distance is along the sweep, not along the surface normal. Keep the tangent,
 * ease off over the last fraction of a second and never spend more than the
 * remaining clearance in one step. A receding or parallel contact does nothing. */
static inline float slide(V3& velocity, V3 normal, float distance, float dt)
{
    const float speed = len(velocity), closing = -dot(velocity, normal);
    if (!(speed > 0 && closing > 0 && dt > 0 && distance >= 0)) return 0;
    const float time = distance / speed;
    const float soft = ramp(1 - time / .24f) * (1 - expf(-dt * 12));
    const float remove = closing * fmaxf(soft, 1 - time / dt);
    velocity = velocity + normal * remove;
    return remove;
}

/* Keep some of the motion along a steeply approached wall. Redirect only
 * speed that the slide just removed. On a square approach the nose is
 * already being guided over the lip (under it near the flight ceiling). */
static inline V3 deflect(V3 in, V3 normal, float removed, bool down)
{
    const float speed = len(in), closing = -dot(in, normal);
    if (!(removed > 0 && speed > 1 && closing > .6f * speed && fabsf(normal.y) < .65f)) return {};
    const V3 tangent = in + normal * closing;
    const float along = len(tangent), sign = down ? -1.f : 1.f;
    const V3 up = (V3{0, 1, 0} - normal * normal.y) * sign;
    const float aim = ramp((along / speed - .08f) / .28f);
    const V3 way = tangent * (aim / fmaxf(1, along)) + up * (1 - aim);
    const float redirect = .40f * removed * ramp((closing / speed - .6f) / .32f);
    return way * (redirect / fmaxf(1, len(way)));
}
