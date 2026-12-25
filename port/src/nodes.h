/* A menu or HUD layout of the game while it loads: a tree of typed nodes with named variables in guest memory, from which
 * the menu system builds its objects. The port changes or adds nodes before that happens (func_0064ADC4, game_menu.cpp).
 *
 * Definition: root {char* parents[32], +80 count, +84 first node}; node {char* type, char* name, next, first child, first
 * variable}; variable {next, char* name, u8 type, u16 level, u32 value}. Types: 1 number, 2 word of a list, 3 text, 4 yes/no,
 * 6 file name, 7 colour, 9 name of a text. */
#pragma once
#include "lair.h"
#include <stdio.h>
#include <string.h>

uint32_t lair_guest_new(ppu_context* ctx, uint32_t size);                  /* the game's operator new (game_menu.cpp) */
void     lair_prompt_layout(ppu_context* ctx, const char* name, uint32_t top);      /* prompts.cpp */
uint32_t lair_text(ppu_context* ctx, uint32_t texts, const char* name, uint32_t entry);             /* texts.cpp: the port's words for it, or entry */

static inline const char* g_str(uint32_t ea) { return ea ? (const char*)vm_base + ea : ""; }
static inline bool g_is(uint32_t ea, const char* s) { return ea && !strcmp(g_str(ea), s); }

static inline uint32_t node_next(uint32_t n) { return g_r32(n + 8); }
static inline uint32_t node_child(uint32_t n) { return g_r32(n + 0xC); }
static inline uint32_t node_find(uint32_t node, const char* name, uint32_t* prev = nullptr, uint32_t* parent = nullptr, uint32_t up = 0)
{
    for (uint32_t before = 0; node; before = node, node = node_next(node)) {
        if (g_is(g_r32(node + 4), name)) { if (prev) *prev = before; if (parent) *parent = up; return node; }
        if (const uint32_t r = node_find(node_child(node), name, prev, parent, node)) return r;
    }
    return 0;
}
static inline uint32_t node_sibling(uint32_t node, const char* type) { for (; node; node = node_next(node)) if (g_is(g_r32(node), type)) return node; return 0; }
static inline uint32_t node_var(uint32_t node, const char* name)
{ for (uint32_t v = g_r32(node + 0x10); v; v = g_r32(v)) if (g_is(g_r32(v + 4), name)) return v; return 0; }
template <class F> static inline void node_each(uint32_t node, const F& f) { for (; node; node = node_next(node)) { f(node); node_each(node_child(node), f); } }
static inline void node_after(uint32_t node, uint32_t fresh) { if (node && fresh) { g_w32(fresh + 8, node_next(node)); g_w32(node + 8, fresh); } }

/* Guest memory for new nodes: a block taken once, filled again each time its layout loads. */
struct NodePool {
    uint32_t block = 0, at = 0, end = 0;
    bool begin(ppu_context* ctx, uint32_t size) { if (!block) block = lair_guest_new(ctx, size + 16); at = (block + 15) & ~15u; end = at + size; return block != 0; }
    uint32_t put(uint32_t size)
    {
        const uint32_t a = at; at = (at + size + 15) & ~15u;
        if (at > end) { fprintf(stderr, "[menu] out of node memory\n"); at = a; return 0; }
        memset(vm_base + a, 0, size); return a;
    }
    uint32_t text(const char* s) { const uint32_t n = (uint32_t)strlen(s) + 1, a = put(n); if (a) memcpy(vm_base + a, s, n); return a; }
    uint32_t var(const char* name, int type, uint32_t value, uint32_t next = 0)
    { const uint32_t a = put(0x10); if (!a) return 0; g_w32(a, next); g_w32(a + 4, text(name)); vm_base[a + 8] = (uint8_t)type; g_w32(a + 0xC, value); return a; }
    uint32_t node(uint32_t type, uint32_t name, uint32_t child, uint32_t vars)
    { const uint32_t a = put(0x14); if (!a) return 0; g_w32(a, type); g_w32(a + 4, name); g_w32(a + 0xC, child); g_w32(a + 0x10, vars); return a; }
    uint32_t vars(uint32_t v)                                                /* a copy of a list, in its order */
    {
        uint32_t first = 0, last = 0;
        for (; v; v = g_r32(v)) { const uint32_t k = put(0x10); if (!k) return first; memcpy(vm_base + k, vm_base + v, 0x10); g_w32(k, 0); if (last) g_w32(last, k); else first = k; last = k; }
        return first;
    }
    uint32_t copy(uint32_t n)                                                /* a node with everything below it */
    {
        const uint32_t a = put(0x14); if (!a) return 0;
        memcpy(vm_base + a, vm_base + n, 0x14); g_w32(a + 8, 0); g_w32(a + 0xC, 0); g_w32(a + 0x10, vars(g_r32(n + 0x10)));
        uint32_t last = 0;
        for (uint32_t c = node_child(n); c; c = node_next(c)) { const uint32_t k = copy(c); if (!k) break; if (last) g_w32(last + 8, k); else g_w32(a + 0xC, k); last = k; }
        return a;
    }
};
