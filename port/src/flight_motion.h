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
