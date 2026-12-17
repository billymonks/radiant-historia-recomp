/*
 * Replaces overlay 0, the copy protection, which is encrypted in the ROM and cannot be translated.
 *
 * The game calls six checks, in pairs of "detect X" and "detect not X", each with a callback. On a
 * real cartridge the first returns 0 and the second the callback's result.
 */
#include "rt_internal.h"

static u32 call_cb(Cpu *c)
{
    u32 cb = c->r[0], ret = c->r[14];
    c->r[0] = c->r[1];
    c->r[14] = 0xFFFFFF10u;
    rt_host_frame(c, 1);
    if (rt_call(c, cb) != 0xFFFFFF10u) rt_fatal("protection callback did not return");
    rt_host_frame(c, -1);
    c->r[14] = ret;
    return ret;
}

static u32 not_detected(Cpu *c)
{
    c->r[0] = 0;
    return c->r[14];
}

/* The overlay's static initializers (its ctor table at 0x021785B8) only set up the
 * overlay's own dispatch tables. Nothing uses those once the checks are replaced. */
static u32 ctor_nop(Cpu *c)
{
    return c->r[14];
}

typedef struct Hle {
    u32 addr;
    RtFn fn;
} Hle;

static const Hle k_hle9[] = {
    {0x02176DA0, not_detected},
    {0x02176DDC, call_cb},
    {0x02176E18, not_detected},
    {0x02176E54, call_cb},
    {0x02176E90, not_detected},
    {0x02176ECC, call_cb},
    {0x02176F08, ctor_nop},
    {0x021774B0, ctor_nop},
    {0x02177838, ctor_nop},
    {0x02178094, ctor_nop},
    {0x0217854C, ctor_nop},
};

RtFn rt_hle_find(Cpu *c, u32 addr)
{
    size_t i;
    if (c->id != HW_ARM9) return NULL;
    for (i = 0; i < sizeof k_hle9 / sizeof k_hle9[0]; i++)
        if (k_hle9[i].addr == addr) return k_hle9[i].fn;
    return NULL;
}
