#include "lair.h"

void func_003D2C3C_lifted(ppu_context*);
void func_003D2B58_lifted(ppu_context*);

/* A projectile can expire outside every water patch. 003D2FB0 returns
 * -1 there. Unlike 001D609C the two splash paths (0029D4DC, 0029E848)
 * pass it straight to the patch scale lookup and the effect inserter.
 * Avoid indexing the table before its beginning and linking an effect
 * into an invalid tree. Damage and the rest of the impact still run. */
void func_003D2C3C(ppu_context* ctx)
{
    if ((uint32_t)ctx->gpr[3] != ~0u) { func_003D2C3C_lifted(ctx); return; }
    ctx->fpr[1] = 1;    /* the caller divides by this before submitting */
}

void func_003D2B58(ppu_context* ctx)
{
    if ((uint32_t)ctx->gpr[3] != ~0u) { func_003D2B58_lifted(ctx); return; }
    ctx->gpr[3] = 0;
}
