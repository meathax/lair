/* hooks.py renames the lifted body in every build. Only the recording is developer-only. */
#include "lair.h"
#ifdef LAIR_DEV
#include <windows.h>
extern "C" void spu_ring_put(int kind, uint32_t wid, uint32_t spu, uint32_t pc, uint32_t ea, uint32_t lsa, uint32_t cmd, uint32_t size, const void* data, uint32_t n);
#endif
void func_004775B4_lifted(ppu_context* ctx);
void func_004775B4(ppu_context* ctx)
{
#ifdef LAIR_DEV
    const uint32_t q = (uint32_t)ctx->gpr[3], slot = (uint32_t)ctx->gpr[5], obj = (uint32_t)ctx->gpr[7], n = (uint32_t)ctx->gpr[6];
    const uint32_t before = g_r32(q + 0x4D0);
#endif
    func_004775B4_lifted(ctx);
#ifdef LAIR_DEV
    const uint32_t w = g_r32(q + 0x4C8 + 4 * (g_r32(q + 0x4D0) & 1));
    spu_ring_put(3, before, g_r32(q + 0x4D0), n, slot, obj, GetCurrentThreadId(), g_r32(w + 0x24), vm_base + slot, 0x60);
#endif
}
