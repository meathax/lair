/* The port's entries in the game's own menus.
 *
 * Every menu of the game is a graph of nodes loaded from its archive (Pause, Options, Main ...): a definition of typed
 * nodes with named variables, from which the menu system builds its objects. Before it does, this file links a few nodes
 * of its own into the definition: a button made from the game's button template, so it looks, moves and sounds like its
 * neighbours. Pressing it runs the game's "push a menu" behaviour with a menu name that only this file knows. */
#include "lair.h"
#include "ui.h"
#include "settings.h"
#include "nodes.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <string>

void func_0064ADC4_lifted(ppu_context* ctx);       /* (graph, name, root, copy) build a graph from its definition */
void func_00712774_lifted(ppu_context* ctx);       /* the behaviour that pushes or pops a menu */
void func_0068ACE8_lifted(ppu_context* ctx);       /* (texts, name) -> entry {char* name, u16* text, f32 scale, u32 flags, u32 line} */
void func_0071BC34_lifted(ppu_context* ctx);       /* (menu input, f1 seconds) buttons, their repeat, and the idle time that starts the trailer */
void func_0044C134(ppu_context* ctx);              /* operator new */

enum { BLOCK = 0x1000, MENUS = 2 };
static NodePool s_pool[MENUS]; static NodePool* P;

uint32_t lair_guest_new(ppu_context* ctx, uint32_t size)
{
    GuestCall c(ctx); c.gpr[3] = size; c.gpr[1] -= 0x200; func_0044C134(&c); return (uint32_t)c.gpr[3];
}

/* A button like `like`, opening `menu`, with the text `text` (see the text hook below). */
static uint32_t button_like(uint32_t like, const char* name, const char* text, const char* menu)
{
    const uint32_t words = node_sibling(g_r32(like + 0xC), "igui_ElementText");
    uint32_t stack = 0; for (uint32_t c = g_r32(like + 0xC); c; c = g_r32(c + 8)) if (g_is(g_r32(c + 4), "Action: OnSelect")) stack = c;
    const uint32_t tv = words ? node_var(words, "TextEntry") : 0;
    if (!stack || !tv) return 0;
    const uint32_t push = P->node(P->text("igui_Behavior_UI_MenuPushPop"), P->text("Bvr: PC"), 0, P->var("menuName", 6, P->text(menu), P->var("screenName", 3, P->text("PC"))));
    const uint32_t on = P->node(g_r32(stack), g_r32(stack + 4), push, g_r32(stack + 0x10));
    const uint32_t label = P->node(g_r32(words), P->text("Txt: PC"), 0, P->var("TextEntry", vm_base[tv + 8], P->text((std::string(text) + "@" + g_str(g_r32(tv + 0xC))).c_str())));
    /* what the neighbour does when it gets the focus (its arrows and prompts) */
    uint32_t focus = 0; for (uint32_t c = g_r32(like + 0xC); c; c = g_r32(c + 8)) if (g_is(g_r32(c + 4), "Action: OnFocus")) focus = P->node(g_r32(c), g_r32(c + 4), g_r32(c + 0xC), g_r32(c + 0x10));
    if (!on || !label) return 0;
    g_w32(label + 8, focus ? focus : on); if (focus) g_w32(focus + 8, on);
    /* its variables without a position or "start here": the column places it */
    uint32_t vars = 0;
    for (uint32_t v = g_r32(like + 0x10); v; v = g_r32(v)) {
        const char* n = g_str(g_r32(v + 4)); if (strstr(n, "Position.x") || strstr(n, "Position.y") || !strcmp(n, "DefaultToThisButton")) continue;
        const uint32_t k = P->put(0x10); if (!k) return 0; memcpy(vm_base + k, vm_base + v, 0x10); g_w32(k, vars); vars = k;
    }
    return P->node(g_r32(like), P->text(name), label, vars);
}

/* "Skip Logos": the menu that plays the film with the THX and studio logos no longer starts it and does not wait for its
 * end. It still waits for the game to have copied what the main menu needs, and then opens that. */
static void skip_logos(uint32_t top)
{
    uint32_t before = 0, stack = 0; const uint32_t play = node_find(top, "Bvr: Play THX video", &before, &stack), end = node_find(top, "Bvr: If GameValue: Video Reached End >= 1.0");
    const uint32_t value = end ? node_var(end, "Value") : 0; if (!play || !value) return;
    if (before) g_w32(before + 8, g_r32(play + 8)); else g_w32(stack + 0xC, g_r32(play + 8));
    g_wf(value + 0xC, 0); fprintf(stderr, "[menu] MainIntro: film skipped\n");
}

/* Let Select take the game's normal exit from a film, including on the first viewing. */
static void film_controls(ppu_context* ctx, const char* name, uint32_t top)
{
    if (!_stricmp(name, "MainIntro")) {
        if (lair_set[S_SKIP_INTRO]) { skip_logos(top); return; }
        /* Stop the trailer immediately. Its OnValueChange stack still waits for the main menu to finish loading. */
        const uint32_t delay = node_find(top, "Bvr: input delay 10 seconds");
        if (const uint32_t duration = delay ? node_var(delay, "igui_CommonBehavior.Duration") : 0) g_wf(duration + 0xC, 0);
        const uint32_t button = node_find(top, "Btn: Skip");
        const uint32_t select = button ? node_child(button) : 0;
        const uint32_t fade = select ? node_sibling(node_child(select), "igui_Behavior_Attrib_Color") : 0;
        if (fade) g_w32(select + 0xC, fade);
        return;
    }
    if (!_stricmp(name, "HUD") || !_stricmp(name, "HUD_720") || !_stricmp(name, "HUD_480")) {
        uint32_t stack = 0;
        const uint32_t gate = node_find(top, "Bvr: if value vid skippable != 0", nullptr, &stack);
        if (stack && node_child(stack) == gate && node_next(gate)) g_w32(stack + 0xC, node_next(gate));
        return;
    }

    /* Extras and the credits listen for Back only. Keep Back and give Select the same action. */
    static const char* const players[] = { "TemplateVideoPlayer", "VideoPlayerChicken", "VideoPlayerHotCoffee", "Credits", "TemplateCreditsScreen" };
    static NodePool pools[_countof(players) + 1];
    size_t i = 0;
    while (i < _countof(players) && _stricmp(name, players[i])) ++i;
    if (i == _countof(players) && _strnicmp(name, "Credits_", 8)) return;
    const uint32_t back = node_find(top, "Action: OnBack");
    const uint32_t stack = back ? back : node_find(top, "Action: On Back");
    if (!stack || node_find(top, "Action: Film Select")) return;
    NodePool& pool = pools[i];
    if (!pool.begin(ctx, 0x800)) return;
    const uint32_t select = pool.copy(stack);
    const uint32_t event = select ? node_var(select, "EventType") : 0;
    if (!event) return;
    const uint32_t first = node_child(select);
    const uint32_t value = first ? node_var(first, "GameValue") : 0;
    if (value && g_is(g_r32(value + 0xC), "Value: CreditsSkippable")) g_w32(select + 0xC, node_next(first));
    g_w32(select + 4, pool.text("Action: Film Select"));
    g_w32(event + 0xC, pool.text("OnSelect"));
    node_after(stack, select);
}

static void patch(ppu_context* ctx, const char* name, uint32_t root)
{
    static const char* const menus[MENUS] = { "Pause", "Main" };
    int m = 0; std::string n(name); if (const size_t dot = n.find('.'); dot != std::string::npos) n.resize(dot);
    if (root) film_controls(ctx, n.c_str(), g_r32(root + 0x84));
    if (root) lair_prompt_layout(ctx, n.c_str(), g_r32(root + 0x84));
    while (m < MENUS && _stricmp(n.c_str(), menus[m])) m++;
    if (m == MENUS || !root || node_find(g_r32(root + 0x84), "Btn: PC Settings") || node_find(g_r32(root + 0x84), "Btn: Quit")) return;
    P = &s_pool[m]; if (!P->begin(ctx, BLOCK)) return;
    const uint32_t top = g_r32(root + 0x84); bool ok = false;
    if (m == 0) {                                                               /* the rows stack upwards from the first */
        const uint32_t first = node_find(top, "Btn: abort mission"), like = node_find(top, "Btn: options");
        if (first && like) { const uint32_t b = button_like(like, "Btn: PC Settings", "lair/pc_settings", "LairPC"); node_after(first, b); ok = b != 0;
            if (const uint32_t y = node_var(first, "igui_CommonElement.Position.y")) if (ok) g_wf(y + 0xC, g_rf(y + 0xC) - .05f); }
    } else {                                                                    /* also upwards: Quit, Extras, PC Settings, Options, Start */
        const uint32_t online = node_find(top, "Btn: Sony Online"), extras = node_find(top, "Btn: Extras"), like = node_find(top, "Btn: Options");
        const uint32_t quit = online && extras && like ? button_like(like, "Btn: Quit", "lair/quit", "LairQuit") : 0;
        const uint32_t pc = quit ? button_like(like, "Btn: PC Settings", "lair/pc_settings", "LairPC") : 0;
        if (pc) {                                                               /* the PlayStation network entry has nothing behind it */
            g_w32(online + 4, g_r32(quit + 4)); g_w32(online + 0xC, g_r32(quit + 0xC));
            node_after(extras, pc); ok = true;
        }
    }
    fprintf(stderr, "[menu] %s: %s (%u bytes)\n", menus[m], ok ? "own entry added" : "not as expected, left alone", P->at - (P->end - BLOCK));
}

void func_0064ADC4(ppu_context* ctx)
{
    patch(ctx, g_str((uint32_t)ctx->gpr[4]), (uint32_t)ctx->gpr[5]);
    func_0064ADC4_lifted(ctx);
}

/* Behaviour: +44 done, +50 variables {char* menu, char* screen, u8 pop}. */
void func_00712774(ppu_context* ctx)
{
    const uint32_t self = (uint32_t)ctx->gpr[3], v = g_r32(self + 0x50); const char* menu = v ? g_str(g_r32(v)) : "";
    if (!strncmp(menu, "Lair", 4)) {
        vm_base[self + 0x44] = 1;
        if (!strcmp(menu, "LairQuit")) lair_quit_question(); else lair_pc_menu(true);
        return;
    }
    func_00712774_lifted(ctx);
}

/* No idle time passes under a page of ours: the main menu would start its trailer behind PC SETTINGS after 45 seconds. */
void func_0071BC34(ppu_context* ctx)
{
    if (lair_ui_open) ctx->fpr[1] = 0;
    func_0071BC34_lifted(ctx);
}

/* --- texts ------------------------------------------------------------------------------- */

/* "lair/<which>@<the game's text it stands next to>": the neighbour's entry (its alignment) with the port's words. */
static uint32_t own_text(ppu_context* ctx, const char* name)
{
    static struct { std::string name; uint32_t ea; } made[16]; static int n;
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < n; i++) if (made[i].name == name) { const uint32_t e = made[i].ea; ReleaseSRWLockExclusive(&lock); return e; }
    ReleaseSRWLockExclusive(&lock);
    const char* at = strchr(name, '@'); if (!at || n == 16) return 0;
    const char* words = !strncmp(name, "lair/quit", 9) ? "QUIT TO WINDOWS" : "PC SETTINGS";
    const uint32_t len = (uint32_t)strlen(words), mem = lair_guest_new(ctx, 0x20 + 2 * len + 2 + (uint32_t)strlen(name) + 1); if (!mem) return 0;
    GuestCall c(ctx);
    const size_t near_len = strlen(at + 1) + 1;
    const uint32_t near_name = near_len <= 0x180 ? (uint32_t)((c.gpr[1] - 0x200) & ~0xFull) : lair_guest_new(ctx, (uint32_t)near_len);
    if (!near_name) return 0;
    c.gpr[1] = (near_len <= 0x180 ? near_name : (uint32_t)c.gpr[1]) - 0x200;
    memcpy(vm_base + near_name, at + 1, near_len); c.gpr[4] = near_name; func_0068ACE8_lifted(&c);
    const uint32_t like = (uint32_t)c.gpr[3]; if (!like) return 0;
    memcpy(vm_base + mem, vm_base + like, 0x14);
    for (uint32_t i = 0; i <= len; i++) { vm_base[mem + 0x20 + 2 * i] = 0; vm_base[mem + 0x21 + 2 * i] = (uint8_t)words[i]; }
    strcpy((char*)vm_base + mem + 0x20 + 2 * len + 2, name);
    g_w32(mem, mem + 0x20 + 2 * len + 2); g_w32(mem + 4, mem + 0x20);
    AcquireSRWLockExclusive(&lock); if (n < 16) made[n++] = { name, mem }; ReleaseSRWLockExclusive(&lock);
    return mem;
}

void func_0068ACE8(ppu_context* ctx)
{
    const char* name = g_str((uint32_t)ctx->gpr[4]);
    if (!strncmp(name, "lair/", 5)) { ctx->gpr[3] = own_text(ctx, name); return; }
    const uint32_t texts = (uint32_t)ctx->gpr[3]; func_0068ACE8_lifted(ctx);
    if (ctx->gpr[3]) ctx->gpr[3] = lair_text(ctx, texts, name, (uint32_t)ctx->gpr[3]);
}
