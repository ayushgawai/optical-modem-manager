#ifndef OM_MODEL_H
#define OM_MODEL_H
#include "om_regs.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

/* Caller serializes the entire operation, including validation and commit. */
static inline int om_valid(const struct om_config *c)
{
    if (c->rate != 100 && c->rate != 200 && c->rate != 400)
        return 0;
    if (c->modulation != 4 && c->modulation != 16)
        return 0;
    if (c->modulation == 4 && c->rate > 200)
        return 0;
    return c->slots == c->rate / 25 && c->first < 16 &&
           c->slots <= 16 - c->first;
}

static inline void om_alarm(struct om_bank *b, om_word mask, int active)
{
    om_word old = b->reg[OM_ALARMS];
    b->reg[OM_ALARMS] = active ? old | mask : old & ~mask;
    if (old != b->reg[OM_ALARMS])
        ++b->reg[OM_EVENTS];
}

static inline int om_commit(struct om_bank *b, const struct om_config *c)
{
    if (!om_valid(c))
        return -EINVAL;
    if (b->reg[OM_PENDING_ERROR]) {
        b->reg[OM_PENDING_ERROR] = 0;
        om_alarm(b, OM_IO_ERROR, 1);
        return -EIO;
    }
    b->reg[OM_RATE] = c->rate;
    b->reg[OM_MOD] = c->modulation;
    b->reg[OM_FIRST] = c->first;
    b->reg[OM_SLOTS] = c->slots;
    ++b->reg[OM_GENERATION];
    om_alarm(b, OM_IO_ERROR, 0);
    return 0;
}

static inline int om_fault_set(struct om_bank *b, om_word fault)
{
    switch (fault) {
    case OM_LINK_DOWN: om_alarm(b, OM_LOS, 1); break;
    case OM_LINK_UP: om_alarm(b, OM_LOS, 0); break;
    case OM_FAIL_NEXT: b->reg[OM_PENDING_ERROR] = 1; break;
    default: return -EINVAL;
    }
    return 0;
}

static inline void om_reset(struct om_bank *b)
{
    struct om_bank empty = { {0} };
    struct om_config initial = {100, 4, 0, 4};
    *b = empty;
    om_commit(b, &initial);
}
#endif
