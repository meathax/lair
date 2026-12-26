/* The game's texts that name a control, for a controller with two sticks.
 *
 * The game keeps all its texts under names, in the player's language, with <IMG=cross/IMG> and the like for its button
 * pictures. Nearly all of them stay as they are. Two kinds need other words: where the console's controller had to be
 * tilted, snapped or shaken, and where the port uses one shoulder button for something the console had on two. In English
 * the first kind is replaced as a whole; the second is put right in every language (pairs). In the other languages the
 * lines a level or the HUD shows and that ask for a motion get the English words too: the player's own language would
 * name a move that does nothing. */
#include "lair.h"
#include "nodes.h"
#include "settings.h"
#include <windows.h>
#include <string>
#include <unordered_map>

#define CROSS "<IMG=cross/IMG>"
#define CIRCLE "<IMG=circle/IMG>"
#define SQUARE "<IMG=square/IMG>"
#define TRIANGLE "<IMG=triangle/IMG>"
#define L1 "<IMG=L1/IMG>"
#define R1 "<IMG=R1/IMG>"
#define L2 "<IMG=L2/IMG>"
#define R2 "<IMG=R2/IMG>"

#define PROMPT "InGame/HUD/ControllerPrompts/"
#define DEMO "anark/InGame/SpecificLevels/TGS_Demo/"
#define TUTOR "World_Hub/obs_course/inGame_Feedback"

struct Words { const char* name; const char* text; bool motion = false; };          /* \1, \2: the way to move the stick to climb, to dive; motion: for every language */
static const Words k_english[] = {
    { PROMPT "180",                       "PRESS L3 TO TURN AROUND", true },
    { PROMPT "DodgeLeftOrRight",          "FLICK THE LEFT STICK ASIDE AND PRESS " R1 " TO DODGE", true },
    { PROMPT "ForwardToDash",             "PRESS " R1 " TO DASH", true },
    { PROMPT "Dumbstrike",                "PRESS " CIRCLE " TO STRIKE" },
    { PROMPT "LineUpVertically",          "MOVE THE LEFT STICK UP OR DOWN TO LINE UP", true },
    { PROMPT "MoveAnalogStickDown",       "MOVE THE LEFT STICK DOWN" },
    { PROMPT "MoveAnalogStickLeft",       "MOVE THE LEFT STICK LEFT" },
    { PROMPT "MoveAnalogStickRight",      "MOVE THE LEFT STICK RIGHT" },
    { PROMPT "MoveAnalogStickUp",         "MOVE THE LEFT STICK UP" },
    { PROMPT "MoveDown",                  "MOVE THE LEFT STICK DOWN" },
    { PROMPT "MoveLeft",                  "MOVE THE LEFT STICK LEFT" },
    { PROMPT "MoveLeftOrRight",           "MOVE THE LEFT STICK LEFT OR RIGHT" },
    { PROMPT "MoveRight",                 "MOVE THE LEFT STICK RIGHT" },
    { PROMPT "ShakeLeftAndRight",         "SHAKE THE LEFT STICK LEFT AND RIGHT", true },
    { PROMPT "ShakeUpAndDown",            "SHAKE THE LEFT STICK UP AND DOWN", true },
    { PROMPT "TiltControllerToMoveCameraInSlowMow", "USE THE RIGHT STICK TO MOVE THE CAMERA", true },

    { DEMO "Additional_Text/Dash",        R1 "\nDASH", true },
    { DEMO "Mission_Failed_Hints/Dark_Dragons_are_most_effectively_taken", "Dark Dragons are most effectively taken\ndown using physical engagement. To do\nthis, lock on " L1 "\nand dash towards them " R1 ". Try this now." },
    { DEMO "Mission_Failed_Hints/Destroy_the_catapults_on_towers", "Destroy the catapults on towers by hovering " L2 " " R2 "\nand using flame breath " SQUARE },
    { DEMO "Mission_Failed_Hints/To_land,_descend_and_press", "To land, descend and press " L2 " and " R2 ".\nOnce on the ground, physical attacks are very\neffective against enemy troops." },

    { DEMO "Physical_Combat_Text/Attack_enemy_dragons_by_quickly_snapping", "Attack enemy dragons by pressing " CIRCLE "\nclose to them." },
    { DEMO "Physical_Combat_Text/Lock_onto_enemy_(L1_or_R1)_in_flight", "Lock onto enemy " L1 "\nin flight and dash " R1 "\nto engage enemy." },
    { DEMO "Physical_Combat_Text/Lock_onto_enemy_(L1_or_R1)_in_flight_", "Lock onto enemy " L1 "\nin flight and dash " R1 "\nor strike " CIRCLE " to engage enemy." },
    { DEMO "Physical_Combat_Text/Use_(PS3_Buttons)_in_different_combinations", "You are about to enter Physical Combat:\n" SQUARE "   to flame attack.\n" TRIANGLE " to heavy attack.\n" CROSS "     to light attack.\n" CIRCLE "    to light attack.\n" L1 " " L2 " or " R1 " " R2 " to block\nMove the left stick up to dodge." },
    { DEMO "Physical_Combat_Text/Youre_now_locked_on_to_a_enemy", "You're now locked on to an enemy. To initiate combat\ncontinue to hold " L1 " and press " R1 ".\nTry this now.", true },

    { DEMO "Tutorial_Text/In_the_air,_snap_controller_", "In the air press " R1 "\nto execute a dash" },
    { DEMO "Tutorial_Text/In_the_air,_snap_controller_up_to_", "In the air press down the left stick (L3)\nto change direction quickly" },
    { DEMO "Tutorial_Text/Left_Analog_Stick", "In flight the right stick controls the camera", true },
    { DEMO "Tutorial_Text/Left_Analog_Stick_alt", "Use the left stick to steer the dragon.", true },
    { DEMO "Tutorial_Text/MarsAttack_Tutorial", "Shake the left stick or tap " CIRCLE " to rip your target apart." },
    { DEMO "Tutorial_Text/Press_O_to_claw", "To claw attack enemy Press " CIRCLE "\nor flick the left stick aside and press " R1 "." },
    { DEMO "Tutorial_Text/Press_O_to_claw_enemy", "To claw attack enemy Press " CIRCLE "\nor flick the left stick aside and press " R1 "." },
    { DEMO "Tutorial_Text/Snap_controller_when_on_ground", "Press " R1 " when on ground to\nlunge at the enemy" },
    { DEMO "Tutorial_Text/Tilt_controller_back_to_ascend", "Move the left stick \1 to ascend.", true },
    { DEMO "Tutorial_Text/Tilt_controller_forward_to_descend", "Move the left stick \2 to descend.", true },
    { DEMO "Tutorial_Text/Tilt_controller_right_to_bank_right", "Move the left stick to the right\nto bank right.", true },
    { DEMO "Tutorial_Text/Tilt_controller_to_the_left_to_bank_left", "Move the left stick to the left to bank left.", true },
    { DEMO "Tutorial_Text/Tilt_controller_to_the_right_to_bank_right", "Move the left stick to the right to bank right.", true },
    { DEMO "Tutorial_Text/Tilt_the_controller_left_to_bank_left", "Move the left stick left to bank left and\nfly away from the bridge", true },
    { DEMO "Tutorial_Text/Use_L2_or_R2_to_brake", "To slow your Dragon's speed use\n" L2 " to brake." },
    { DEMO "Tutorial_Text/Use_R2_to_brake", "Use " L2 " to brake" },
    { DEMO "Tutorial_Text/Warbeast_Take_Down_Hint", "Use dash " R1 " or press " CIRCLE " when tethered\nto the Warbeast to take it down." },

    { TUTOR "_1", "The bar on the left side of the screen fills as you kill\nand gain carnage. When it is full, press Up on the\n<IMG=DPad/IMG> to activate your dragon's rage" },
    { TUTOR "_27", "Now that you are latched onto the Rhino\nshake the left stick or tap " CIRCLE " to inflict damage." },
    { TUTOR "_3", "Align your dragon with the enemy and\npress " CIRCLE " to attack!" },
    { TUTOR "_36", "This is the dash course tutorial.\nTo make the dragon dash press " R1 "." },
    { TUTOR "48", "Press " CIRCLE " to engage the enemy." },
    { TUTOR "_4", "To engage the enemy, press " R1 " or " CIRCLE "." },
    { "World_Hub/ocean_1/inGame_Feedback_4", "Shake the left stick or tap " CIRCLE },
    { "World_Hub/ocean_1/inGame_Feedback_74", "Shake the left stick or tap " CIRCLE " to attack!" },
    { "TRC/assigncontroller", "Please connect a controller." },
};

static std::u16string read(uint32_t ea)
{
    std::u16string s; if (ea) for (int i = 0; i < 4096; i++, ea += 2) { const char16_t c = (char16_t)(vm_base[ea] << 8 | vm_base[ea + 1]); if (!c) break; s += c; }
    return s;
}
static std::u16string wide(const std::string& s) { std::u16string o; for (char c : s) o += (char16_t)(uint8_t)c; return o; }

static size_t mark(const std::u16string& t, const char* name, size_t from, size_t* len)      /* <IMG=name/IMG>, any case */
{
    const std::u16string m = wide(std::string("<IMG=") + name + "/IMG>"); *len = m.size();
    for (size_t i = from; i + m.size() <= t.size(); i++) { size_t k = 0; while (k < m.size() && towlower(t[i + k]) == towlower(m[k])) k++; if (k == m.size()) return i; }
    return std::u16string::npos;
}
/* "L1 or R1", "L2 or R2": the port has lock-on and brake on the left one only. Both together (landing, blocking) stay.
 * And the strike in the air is on circle; the game's own text names cross. */
static bool pairs(const char* name, std::u16string* t)
{
    bool did = false;
    for (const char* n : { "Land", "TakeOff", "Take_Off", "Feedback_22", "Feedback_42", "Feedback_43", "FightMode", "different_combinations", "Pull_To_Continue" }) if (strstr(name, n)) return false;
    if (size_t n; !strcmp(name, TUTOR "48")) if (const size_t a = mark(*t, "cross", 0, &n); a != std::u16string::npos) { t->replace(a, n, wide(CIRCLE)); did = true; }
    for (const auto& p : { std::pair<const char*, const char*>{ "L1", "R1" }, { "L2", "R2" } }) {
        size_t la, lb; const size_t a = mark(*t, p.first, 0, &la); if (a == std::u16string::npos) continue;
        const size_t b = mark(*t, p.second, a + la, &lb); if (b == std::u16string::npos || b - a - la > 10) continue;
        t->erase(a + la, b + lb - a - la); did = true;
    }
    return did;
}

uint32_t lair_text(ppu_context* ctx, uint32_t texts, const char* name, uint32_t entry)
{
    static SRWLOCK lock = SRWLOCK_INIT; static std::unordered_map<uint32_t, uint32_t> known[2];         /* the game's entry -> ours (or the same), for either way to climb */
    static int english = -1; const int way = lair_set[S_INVERT_FLY] != 0;
    AcquireSRWLockShared(&lock); const auto it = known[way].find(entry); const uint32_t have = it == known[way].end() ? 0 : it->second; ReleaseSRWLockShared(&lock);
    if (have && g_r32(have) == g_r32(entry)) return have;
    if (english < 0) {
        GuestCall c(ctx); c.gpr[1] -= 0x400; const uint32_t probe = lair_guest_new(ctx, 64); if (!probe) return entry;
        strcpy((char*)vm_base + probe, PROMPT "MoveDown"); extern void func_0068ACE8_lifted(ppu_context*); c.gpr[3] = texts; c.gpr[4] = probe; func_0068ACE8_lifted(&c);
        const uint32_t e = (uint32_t)c.gpr[3]; if (e) english = read(g_r32(e + 4)) == u"MOVE DOWN";
    }
    uint32_t ours = entry; std::u16string t; bool change = false;
    for (const auto& w : k_english) if ((english == 1 || w.motion) && !strcmp(w.name, name)) {
        std::string s; for (const char* p = w.text; *p; p++) if (*p <= 2 && *p > 0) s += (*p == 1) != (way != 0) ? "down" : "up"; else s += *p;
        t = wide(s); change = true; break;
    }
    if (!change) { t = read(g_r32(entry + 4)); change = pairs(name, &t); }
    if (change) {
        const uint32_t mem = lair_guest_new(ctx, 0x20 + 2 * (uint32_t)t.size() + 2);
        if (mem) { memcpy(vm_base + mem, vm_base + entry, 0x14); g_w32(mem + 4, mem + 0x20); for (size_t i = 0; i <= t.size(); i++) { const char16_t c = i < t.size() ? t[i] : 0; vm_base[mem + 0x20 + 2 * i] = (uint8_t)(c >> 8); vm_base[mem + 0x21 + 2 * i] = (uint8_t)c; } ours = mem; }
    }
    AcquireSRWLockExclusive(&lock); known[way][entry] = ours; ReleaseSRWLockExclusive(&lock);
    return ours;
}
