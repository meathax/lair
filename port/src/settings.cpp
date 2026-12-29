/* Lair.ini: "name = value" lines. Unknown names are kept as they are, so an older build does not lose a newer one's. */
#include "lair.h"
#include "settings.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <string>
#include <vector>

extern "C" { extern int g_rsx_aa, g_rsx_aniso, g_rsx_sharpness; extern volatile int g_rsx_display_reload; }

static const char* const n_off_on[] = { "Off", "On" };
static const char* const n_style[] = { "Original", "Enhanced" };
static const char* const n_display[] = { "Windowed", "Borderless", "Full Screen" };
static const char* const n_window[] = { "1280 x 720", "1600 x 900", "1920 x 1080", "2560 x 1440", "3200 x 1800", "3840 x 2160" };
static const char* const n_resolution[] = { "Match the Screen", "1280 x 720 (PS3)", "1920 x 1080", "2560 x 1440", "3840 x 2160", "5120 x 2880", "7680 x 4320" };
static const char* const n_fps[] = { "Original (30)", "60", "90", "120", "144", "165", "240", "Unlimited" };
static const char* const n_aspect[] = { "Original 16:9", "Fill the Screen" };
static const char* const n_aa[] = { "Off", "FXAA", "MSAA 2x", "MSAA 4x", "MSAA 8x" };
static const char* const n_aniso[] = { "Off", "2x", "4x", "8x", "16x" };
static const char* const n_shadows[] = { "Original", "High", "Ultra" };
static const char* const n_invert[] = { "Normal", "Inverted" };

int lair_set[S_COUNT];
const SettingDef lair_setting_defs[S_COUNT] = {
    { "display_mode", 1, 0, 2, 1, "Display Mode", "Borderless covers the whole screen and lets you switch to other programs at once.", n_display },
    { "window_size", 2, 0, 5, 1, "Window Size", "The size of the window when Display Mode is Windowed.", n_window },
    { "resolution", 0, 0, 6, 1, "Resolution", "How finely the game is drawn. Above your screen's own size it smooths edges, at a cost.", n_resolution },
    { "frame_rate", 1, 0, 7, 1, "Frame Rate", "The most frames drawn each second. The game itself always runs at its original speed.", n_fps },
    { "vsync", 1, 0, 1, 1, "V-Sync", "Shows each frame whole. Off lowers the delay but the picture may tear.", n_off_on },
    { "aspect", 1, 0, 1, 1, "Picture Shape", "On a wider screen, show more of the world or keep the original shape with black bars.", n_aspect },
    { "hdr", 0, 0, 1, 1, "HDR", "For screens in HDR mode: brighter fire, sun and spells.", n_off_on },
    { "hdr_white", 200, 80, 500, 10, "HDR Brightness", "How bright ordinary white is in HDR.", nullptr, "%d nits" },

    { "antialiasing", 1, 0, 4, 1, "Edge Smoothing", "Smooths jagged edges. MSAA looks best, FXAA is the fastest.", n_aa },
    { "sharpness", 40, 0, 100, 5, "Sharpness", "Brings out fine detail after edge smoothing in SDR. Set to zero for the original softness.", nullptr, "%d%%" },
    { "anisotropic", 4, 0, 4, 1, "Texture Filtering", "Keeps ground and walls sharp when seen at a low angle.", n_aniso },
    { "shadows", 2, 0, 2, 1, "Shadow Quality", "Finer, softer shadows. Takes effect the next time the game starts.", n_shadows },
    { "motion_blur", 1, 0, 1, 1, "Motion Blur", "The original's blur of the world at speed.", n_off_on },
    { "depth_of_field", 1, 0, 1, 1, "Depth of Field", "The original's soft focus on far things.", n_off_on },
    { "bloom", 100, 0, 100, 10, "Bloom", "The glow around bright light.", nullptr, "%d%%" },
    { "field_of_view", 10, -10, 40, 2, "Field of View", "Shows more of the world at once.", nullptr, "%+d" },

    { "camera", 1, 0, 1, 1, "Flight Camera", "With Enhanced, tap R3 to centre the view or hold it to find the objective. Original uses the PS3 camera.", n_style },
    { "controls", 1, 0, 1, 1, "Flight Controls", "Enhanced: quick turning and R2 to fly faster. Original: the flight of the PS3 game, with buttons for its motion moves.", n_style },
    { "camera_speed", 100, 25, 300, 5, "Camera Speed", "How fast the right stick turns the camera.", nullptr, "%d%%" },
    { "camera_distance", 125, 70, 180, 5, "Camera Distance", "How far the camera stays behind your dragon.", nullptr, "%d%%" },
    { "camera_returns", 1, 0, 1, 1, "Camera Returns", "The camera swings back behind the dragon a moment after you stop moving it. Off: only R3 does that.", n_off_on },
    { "invert_camera", 0, 0, 1, 1, "Camera Up / Down", "Inverted: push up to look down.", n_invert },
    { "turn_speed", 100, 60, 160, 5, "Turn Speed", "How fast the dragon turns, climbs and dives.", nullptr, "%d%%" },
    { "invert_flight", 0, 0, 1, 1, "Flight Up / Down", "Normal: pull back to climb, push forward to dive.", n_invert },
    { "auto_level", 1, 0, 1, 1, "Level Out", "The dragon levels out when you let go of the stick. Off: it keeps its climb or dive, as on PS3.", n_off_on },
    { "mouse_steers", 1, 0, 1, 1, "Mouse Flight", "On: the dragon flies where you look with the mouse. Off: the mouse only looks around.", n_off_on },
    { "lock_on_camera", 1, 0, 1, 1, "Lock-On Camera", "Follow the game's locked target. With Enhanced controls, hold R3 to look ahead.", n_off_on },
    { "camera_shake", 100, 0, 100, 25, "Camera Shake", "How much the view shakes for a moment when you are hit.", nullptr, "%d%%" },

    { "rumble", 100, 0, 100, 10, "Vibration", "The strength of the controller's motors.", nullptr, "%d%%" },
    { "stick_dead_zone", 13, 0, 40, 1, "Stick Dead Zone", "How far a stick moves before anything happens. Raise it if the camera drifts by itself.", nullptr, "%d%%" },
    { "stick_curve", 100, 0, 100, 5, "Stick Curve", "Higher makes small movements finer. The full push stays the same.", nullptr, "%d%%" },
    { "mouse_speed", 100, 10, 400, 5, "Mouse Speed", "How fast the mouse turns the camera.", nullptr, "%d%%" },

    { "volume", 100, 0, 100, 5, "Volume", "Everything at once. Music, effects and voices are in the game's own Options.", nullptr, "%d%%" },
    { "mute_in_background", 1, 0, 1, 1, "Mute in Background", "Silent while another program is in front.", n_off_on },
    { "pause_in_background", 1, 0, 1, 1, "Pause in Background", "Pauses the game when you switch to another program.", n_off_on },
    { "skip_intro", 0, 0, 1, 1, "Skip Logos", "Starts straight at the main menu.", n_off_on },
    { "show_fps", 0, 0, 1, 1, "Show Frame Rate", "A small frame counter in the corner.", n_off_on },
};
static_assert(sizeof lair_setting_defs / sizeof lair_setting_defs[0] == S_COUNT);

const char* const lair_button_names[B_COUNT] = { "cross", "circle", "square", "triangle", "l1", "r1", "select", "start", "l3", "r3", "up", "down", "left", "right", "l2", "r2",
                                                 "forward", "backward", "turn_left", "turn_right" };
int lair_pad[B_PAD], lair_key[B_COUNT][2];
static const int k_keys[B_COUNT][2] = {
    { VK_SPACE, VK_RETURN }, { 'F', VK_BACK }, { VK_LBUTTON, 'R' }, { 'E', 0 }, { VK_RBUTTON, 0 }, { 'Q', VK_MBUTTON }, { VK_TAB, 0 }, { 'P', 0 }, { 'X', 0 }, { 'C', 0 },
    { '1', VK_UP }, { '2', VK_DOWN }, { 'Z', VK_LEFT }, { 'V', VK_RIGHT }, { VK_LCONTROL, 0 }, { VK_LSHIFT, 0 }, { 'W', 0 }, { 'S', 0 }, { 'A', 0 }, { 'D', 0 } };
void lair_buttons_default(void) { for (int i = 0; i < B_PAD; i++) lair_pad[i] = i; memcpy(lair_key, k_keys, sizeof lair_key); }

static std::vector<std::string> s_other;

static std::string ini_path(void)
{
    if (const char* e = getenv("LAIR_INI")) return e;
    char p[1024] = ""; GetModuleFileNameA(NULL, p, sizeof p);
    std::string s(p); return s.substr(0, s.find_last_of("\\/") + 1) + "Lair.ini";
}
static int clamp(int id, int v) { const SettingDef& d = lair_setting_defs[id]; return v < d.lo ? d.lo : v > d.hi ? d.hi : v; }

static bool take(const char* key, int v)
{
    for (int i = 0; i < S_COUNT; i++) if (!_stricmp(key, lair_setting_defs[i].key)) { lair_set[i] = clamp(i, v); return true; }
    int col = -1; const char* n = nullptr;
    if (!_strnicmp(key, "button_", 7)) { col = 0; n = key + 7; } else if (!_strnicmp(key, "key_", 4)) { col = 1; n = key + 4; } else if (!_strnicmp(key, "key2_", 5)) { col = 2; n = key + 5; }
    if (n) for (int i = 0; i < (col ? B_COUNT : B_PAD); i++)
        if (!_stricmp(n, lair_button_names[i])) { if (col) lair_key[i][col - 1] = v & 0xFF; else lair_pad[i] = v & 15; return true; }
    return false;
}

void lair_settings_load(void)
{
    for (int i = 0; i < S_COUNT; i++) lair_set[i] = lair_setting_defs[i].def;
    lair_buttons_default(); s_other.clear();
    FILE* f = fopen(ini_path().c_str(), "r"); if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char key[128]; int v;
        if (line[0] == ';' || !line[0]) continue;
        if (sscanf(line, " %127[^= ] = %d", key, &v) == 2 && take(key, v)) continue;
        s_other.push_back(line);
    }
    fclose(f);
}

void lair_settings_save(void)
{
    const std::string path = ini_path(), tmp = path + ".new";
    FILE* f = fopen(tmp.c_str(), "w"); if (!f) return;
    fprintf(f, "; Lair for PC. Change these in the game: PC SETTINGS (F1, or both sticks pressed in).\n");
    for (int i = 0; i < S_COUNT; i++) fprintf(f, "%s = %d\n", lair_setting_defs[i].key, lair_set[i]);
    fprintf(f, "; Buttons: 0 cross (A), 1 circle (B), 2 square (X), 3 triangle (Y), 4 L1, 5 R1, 6 select, 7 start, 8 L3, 9 R3, 10-13 D-pad up down left right, 14 L2, 15 R2. Keys: Windows key codes.\n");
    for (int i = 0; i < B_PAD; i++) fprintf(f, "button_%s = %d\n", lair_button_names[i], lair_pad[i]);
    for (int i = 0; i < B_COUNT; i++) fprintf(f, "key_%s = %d\nkey2_%s = %d\n", lair_button_names[i], lair_key[i][0], lair_button_names[i], lair_key[i][1]);
    for (const auto& s : s_other) fprintf(f, "%s\n", s.c_str());
    if (fclose(f)) return;
    const DWORD a = GetFileAttributesA(path.c_str()); if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_READONLY) SetFileAttributesA(path.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
    /* a virus scanner or a cloud folder may have the old file open for a moment */
    for (int i = 0; !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING); i++) {
        const DWORD e = GetLastError();
        if (i == 10 || (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION && e != ERROR_LOCK_VIOLATION)) { fprintf(stderr, "[settings] %s was not saved (error %lu)\n", path.c_str(), e); DeleteFileA(tmp.c_str()); return; }
        Sleep(20);
    }
}

/* ---- telling the renderer ------------------------------------------------------------ */

int lair_fps_limit(void) { static const int k[] = { 30, 60, 90, 120, 144, 165, 240, 0 }; return k[lair_set[S_FPS] & 7]; }

/* The game draws 1280 x 720; everything else is a multiple of that. */
static float s_scale;            /* what the renderer was last told */
static float scale(void)
{
    static const float k[] = { 0, 1, 1.5f, 2, 3, 4, 6 }; const int r = lair_set[S_RESOLUTION];
    if (r > 0) return k[r];
    static const int wh[] = { 720, 900, 1080, 1440, 1800, 2160 };
    float h = (float)wh[lair_set[S_WINDOW]], w = h * 16 / 9;
    if (lair_set[S_DISPLAY]) {
        MONITORINFO mi = { sizeof mi }; HWND own = FindWindowA("ps3recomp_d3d12_engine", NULL);
        const POINT at = { 0, 0 }; HMONITOR m = own ? MonitorFromWindow(own, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(at, MONITOR_DEFAULTTOPRIMARY);
        if (GetMonitorInfoA(m, &mi)) { h = (float)(mi.rcMonitor.bottom - mi.rcMonitor.top); w = (float)(mi.rcMonitor.right - mi.rcMonitor.left); }
    }
    const float s = h / 720 < w / 1280 ? h / 720 : w / 1280;
    return s < 1 ? 1 : s > 6 ? 6 : s;
}
static void env(const char* name, const char* fmt, ...)
{ char b[64]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a); _putenv_s(name, b); }

static void video_env(void)
{
    static const char* const mode[] = { "windowed", "borderless", "fullscreen" };
    static const int ww[] = { 1280, 1600, 1920, 2560, 3200, 3840 };
    env("RSX_DISPLAY", "%s", mode[lair_set[S_DISPLAY]]);
    env("RSX_WINDOW", "%dx%d", ww[lair_set[S_WINDOW]], ww[lair_set[S_WINDOW]] * 9 / 16);
    s_scale = scale(); env("RSX_SCALE", "%.4f", s_scale);
    env("RSX_VSYNC", "%d", lair_set[S_VSYNC]);
    env("RSX_HDR", "%d", lair_set[S_HDR]);
    env("RSX_HDR_WHITE", "%d", lair_set[S_HDR_WHITE]);
}
static void video_live(void)
{
    static const int aa[] = { 0, 1, 2, 4, 8 };
    g_rsx_aa = aa[lair_set[S_AA]]; g_rsx_aniso = 1 << lair_set[S_ANISO];
    g_rsx_sharpness = lair_set[S_SHARPNESS];
}
/* A developer run may set the renderer's own switches: then the file's stay out of the way. */
static bool own_video(void) { const char* e = getenv("LAIR_VIDEO"); return e && *e == '0'; }

void lair_settings_startup(void)
{
    if (own_video()) return;
    video_env(); video_live();
    static const char* const sh[] = { "low", "medium", "high" }; env("RSX_SHADOW_QUALITY", "%s", sh[lair_set[S_SHADOWS]]);
    if (!lair_set[S_SHADOWS]) env("RSX_SHADOW_SCALE", "%d", 1);      /* "Original": the game's own map size, whatever the picture's */
}

void lair_settings_follow_screen(void)
{
    static ULONGLONG next; static float last; const ULONGLONG t = GetTickCount64();
    if (t < next) return;
    next = t + 500;
    if (lair_set[S_RESOLUTION] || !lair_set[S_DISPLAY] || own_video()) return;
    /* A minimised window is on no screen. A new size counts when it is seen twice: screens change in steps. */
    HWND own = FindWindowA("ps3recomp_d3d12_engine", NULL); if (!own || IsIconic(own)) return;
    const float now = scale();
    if (now == last && fabsf(now - s_scale) > .0005f) { video_env(); g_rsx_display_reload = 1; }
    last = now;
}

void lair_setting_put(int id, int value)
{
    if (id < 0 || id >= S_COUNT) return;
    value = clamp(id, value);
    const int old = lair_set[id];
    if (old == value) return;
    lair_set[id] = value; lair_settings_save();
    if (!own_video()) {
        if (id == S_DISPLAY || id == S_RESOLUTION || id == S_VSYNC || id == S_HDR || id == S_HDR_WHITE ||
            (id == S_WINDOW && lair_set[S_DISPLAY] == 0)) {
            video_env();
            if (id != S_HDR_WHITE || lair_set[S_HDR]) g_rsx_display_reload = 1;
        }
        if (id == S_AA || id == S_ANISO) {
            video_live();
            if (id == S_AA && (old >= 2 || value >= 2)) g_rsx_display_reload = 1;
        }
        if (id == S_SHARPNESS) g_rsx_sharpness = value;
    }
}
