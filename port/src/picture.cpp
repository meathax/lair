/* The player's say in how the game puts its picture together.
 *
 * "HDR Final Combine" (func_004CF308) is the last full-screen pass: scene + bloom + depth of field + motion blur + colour
 * correction. Which effects are on decides which of the disc's ready-made shaders is asked for, and only the combinations
 * the game itself uses exist: switching one off leaves the world black. So they all stay on, and the player's settings
 * change the values the shader is given: func_004E00C0(shader, {char* name, u32 type, u32 count, pad, value at +10}). */
#include "lair.h"
#include "settings.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

void func_004CF308_lifted(ppu_context* ctx);
void func_004E00C0_lifted(ppu_context* ctx);
void func_0054419C_lifted(ppu_context* ctx);
void func_0054945C_lifted(ppu_context* ctx);
void func_003C5390_lifted(ppu_context* ctx);
void func_00010FBC_lifted(ppu_context* ctx);

static thread_local bool t_combine;
void func_004CF308(ppu_context* ctx) { t_combine = true; func_004CF308_lifted(ctx); t_combine = false; }

void func_004E00C0(ppu_context* ctx)
{
    if (t_combine) {
        const uint32_t p = (uint32_t)ctx->gpr[4], v = p + 0x10; const char* const name = (const char*)vm_base + g_r32(p);
        if (!lair_set[S_MOTION_BLUR] && (!strcmp(name, "mMotionBlurScale") || !strcmp(name, "mMotionBlurIntensity"))) g_wf(v, 0);
        if (!lair_set[S_DOF] && !strcmp(name, "mDOFscale")) g_wf(v, 0);
        if (lair_set[S_BLOOM] < 100 && !strncmp(name, "mBloomWeights", 13)) {
            /* the shader multiplies the sum of the blurred pictures by its own alpha: a weight counts twice */
            const float k = sqrtf(lair_set[S_BLOOM] * .01f); const int n = name[13] == '0' ? 4 : 2;
            for (int i = 0; i < n; i++) g_wf(v + i * 4, g_rf(v + i * 4) * k);
        }
    }
    func_004E00C0_lifted(ctx);
}

/* No heat haze. Before the game draws it, GAMEheatHazeVisitor looks at what is in view (object flag 0x80: a strip along the
 * horizon of some levels, fireballs, dragons) until this says "found" (visitor +4, returns 0 to stop looking). Only then is
 * the picture copied at half size and drawn back wavering. Here the search ends at once with nothing found. */
void func_00010FBC(ppu_context* ctx)
{
    ctx->gpr[3] = 0;
}

/* ---- field of view and picture shape ------------------------------------------------------------------------------
 *
 * Camera: +90 "the vertical angle is given", +94 horizontal and +98 vertical angle in degrees, +B4 near, +B8 far, +520
 * parallel projection (+A4 left right bottom top). func_0054419C derives the projection and the culling volume from
 * them and the view's shape. The world's cameras give the vertical angle; in flight it is 32.5 degrees, 54.8 across. */
static volatile LONG64 s_scene;                /* when a cutscene last moved its camera */
void func_003C5390(ppu_context* ctx) { InterlockedExchange64(&s_scene, (LONG64)GetTickCount64()); func_003C5390_lifted(ctx); }

/* "Fill the Screen" on a wider screen than 16:9: the view of the world is widened to the screen's shape and drawn into the
 * same frame, which is then shown at that shape. The game's own pages, films and texts keep their shape in the middle. */
extern "C" { void rsx_present_set_frame_shape(float); float rsx_present_window_aspect(void); }
static const float WIDE = 16.f / 9;
static float s_shape;                          /* 0 = as the game made it */
static float shape_now(void)
{
    const float a = rsx_present_window_aspect(), old = s_shape;
    s_shape = lair_set[S_ASPECT] && a > WIDE + .02f ? a < 4 ? a : 4 : 0;
    if (s_shape != old) rsx_present_set_frame_shape(s_shape);
    return s_shape;
}

void func_0054945C(ppu_context* ctx)
{
    func_0054945C_lifted(ctx);
    if (s_shape > 0 && fabs(ctx->fpr[1] - WIDE) < .01) ctx->fpr[1] = s_shape;
}

void func_0054419C(ppu_context* ctx)
{
    const uint32_t cam = (uint32_t)ctx->gpr[3];
    if (g_r32(cam + 0x520)) {                                                  /* flat: the camera of the game's 2D layer is 2 wide and 1.125 high */
        const bool page = fabsf(g_rf(cam + 0xA4) - .5625f) < .001f && fabsf(g_rf(cam + 0xAC) + 1) < .001f; const float a = page ? shape_now() : 0;
        if (a > 0) { g_wf(cam + 0xAC, -a / WIDE); g_wf(cam + 0xB0, a / WIDE); }
        func_0054419C_lifted(ctx);
        if (a > 0) { g_wf(cam + 0xAC, -1); g_wf(cam + 0xB0, 1); }
        return;
    }
    const float rad = 3.14159265f / 180;
    if (!vm_base[cam + 0x90]) {                                                /* the pages' camera for things with depth gives the horizontal angle */
        const float h = g_rf(cam + 0x94), v0 = g_rf(cam + 0x98);
        if (shape_now() > 0) { vm_base[cam + 0x90] = 1; g_wf(cam + 0x98, atanf(tanf(h * rad / 2) / WIDE) * 2 / rad); }
        func_0054419C_lifted(ctx); vm_base[cam + 0x90] = 0; g_wf(cam + 0x94, h); g_wf(cam + 0x98, v0);
        return;
    }
    shape_now();
    const float v = g_rf(cam + 0x98);
    if (const int wider = lair_set[S_FOV]; wider && (LONG64)GetTickCount64() - s_scene > 100) {
        const float k = tanf((54.8f + wider) * rad / 2) / tanf(54.8f * rad / 2);
        g_wf(cam + 0x98, atanf(tanf(v * rad / 2) * k) * 2 / rad);
    }
    func_0054419C_lifted(ctx);
    g_wf(cam + 0x98, v);
}
