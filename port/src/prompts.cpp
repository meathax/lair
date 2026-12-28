/* The game's own button prompts, kept as they are and set right where the port's controls differ from the console's.
 *
 * What the picture of the controller shows is a number the game keeps under the name "Value: Animated Controller" (10 =
 * lock on, 22 = fire ...). func_0033F478 takes it from a table with an entry for every kind of prompt; the layout
 * TemplateHudButtons has a group of pictures and a text for every number. Moves that were gestures with the motion
 * controller get numbers, and groups, of their own, made of the same pictures: another shoulder button or stick lights up. */
#include "lair.h"
#include "nodes.h"
#include <string>

void func_0033F478_lifted(ppu_context* ctx);       /* the prompts' state, once per frame */
void func_007003D4(ppu_context* ctx);              /* (values, name, f1) */

enum : uint32_t { VALUES = 0x103D0D0C, NAME = 0x10030F50, NUMBERS = 0x10030E7C };      /* the values' owner, "Value: Animated Controller", the table */
static const float DASH = 15, DODGE = 16, SIDEWAYS = 29.3f, UPDOWN = 29.4f, TURN = 29.5f, LINE_UP = 29.6f, LOOK = 29.7f;

void func_0033F478(ppu_context* ctx)
{
    static bool once;
    if (!once) {
        once = true;
        static const struct { uint8_t kind; float v; } own[] = {
            { 0x02, DASH }, { 0x0F, DASH }, { 0x34, DASH }, { 0x2B, DODGE }, { 0x14, TURN }, { 0x32, LINE_UP }, { 0x2F, LOOK }, { 0x30, LOOK },
            { 0x03, SIDEWAYS }, { 0x13, SIDEWAYS }, { 0x04, UPDOWN }, { 0x23, UPDOWN }, { 0x24, UPDOWN },
            { 0x05, 28.3f }, { 0x06, 28 }, { 0x07, 28.1f } };               /* down, left, right: the game has these for the stick too */
        for (const auto& e : own) g_wf(NUMBERS + 4 * e.kind, e.v);
    }
    /* Kind 0x2C, "the sticks don't move the dragon": here they do. With no priority (+0xE + kind) no request for it is taken.
     * Its number has to stay the game's own: the layout clears it in steps, and no other prompt comes up before that. */
    const uint32_t state = (uint32_t)ctx->gpr[3]; vm_base[state + 0xE + 0x2C] = 0; if (g_r32(state + 4) == 0x2C) g_w32(state + 4, 0);
    func_0033F478_lifted(ctx);
#ifdef LAIR_DEV
    if (const float test = g_rf(NUMBERS); test != 0) {                      /* scripts/play.py pokef 10030E7C <number>: this prompt, whatever happens */
        GuestCall c(ctx); c.gpr[1] -= 0x200; c.gpr[3] = g_r32(VALUES); c.gpr[4] = NAME; c.fpr[1] = test; if (c.gpr[3]) func_007003D4(&c);
    }
#endif
}

/* Takes the lit button with this picture out of a group. */
static bool without(uint32_t group, const char* picture)
{
    if (!group) return false;
    uint32_t before = 0;
    for (uint32_t k = node_child(group); k; before = k, k = node_next(k))
        if (const uint32_t f = node_var(k, "imageFileName"); f && strstr(g_str(g_r32(f + 0xC)), picture)) { g_w32(before ? before + 8 : group + 0xC, node_next(k)); return true; }
    return false;
}

/* A group for one more number: like one of the game's, with this name, number and text. */
static uint32_t variant(NodePool* p, uint32_t top, const char* like, const char* name, float value, const char* text)
{
    const uint32_t from = node_find(top, like), n = from ? p->copy(from) : 0; if (!n) return 0;
    g_w32(n + 4, p->text(name));
    node_each(node_child(n), [&](uint32_t k) {
        if (const uint32_t t = node_var(k, "TextEntry")) g_w32(t + 0xC, p->text((std::string("InGame/HUD/ControllerPrompts/") + text).c_str()));
        if (g_is(g_r32(k), "igui_Behavior_Game_IfValue")) if (const uint32_t v = node_var(k, "Value")) g_wf(v + 0xC, value);
    });
    node_after(from, n); return n;
}

void lair_prompt_layout(ppu_context* ctx, const char* name, uint32_t top)
{
    static NodePool pool;
    if (_stricmp(name, "TemplateHudButtons") || node_find(top, "igui_GroupDash") || !pool.begin(ctx, 0x4000)) return;
    const char* const LEFT_STICK = "igui_GroupMoveLeftStickLeft";
    const uint32_t dash = variant(&pool, top, "igui_GroupLockOn", "igui_GroupDash", DASH, "ForwardToDash"), dodge = variant(&pool, top, "igui_GroupLockOn", "igui_GroupDodge", DODGE, "DodgeLeftOrRight");
    const uint32_t look = variant(&pool, top, LEFT_STICK, "igui_GroupLook", LOOK, "TiltControllerToMoveCameraInSlowMow");
    bool ok = dash && dodge && look && without(dash, "L1pressed") && without(dodge, "L1pressed");
    if (look) node_each(node_child(look), [&](uint32_t k) { if (node_var(k, "imageFileName")) if (const uint32_t x = node_var(k, "igui_CommonElement.Position.x")) g_wf(x + 0xC, .04f); });
    ok &= variant(&pool, top, LEFT_STICK, "igui_GroupSideways", SIDEWAYS, "MoveLeftOrRight") && variant(&pool, top, LEFT_STICK, "igui_GroupUpDown", UPDOWN, "ShakeUpAndDown") &&
          variant(&pool, top, LEFT_STICK, "igui_GroupHalfTurn", TURN, "180") && variant(&pool, top, LEFT_STICK, "igui_GroupLineUp", LINE_UP, "LineUpVertically");
    ok &= without(node_find(top, "igui_GroupLockOn"), "R1pressed") && without(node_find(top, "igui_GroupPickUpBomb"), "R1pressed") && without(node_find(top, "igui_GroupBrake"), "R2pressed");
    fprintf(stderr, "[prompts] the port's moves: %s (%u bytes)\n", ok ? "added" : "not as expected", pool.at - (pool.end - 0x4000));
}
