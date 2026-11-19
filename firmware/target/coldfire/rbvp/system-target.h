/*
 * Rockbox virtual platform (RBVP): ColdFire system definitions. The generic
 * ColdFire header covers the CPU itself: EMAC, interrupt levels in SR, byte
 * swapping and core_sleep. Its declarations for the MCF5249's peripherals are
 * unused here.
 */
#ifndef RBVP_COLDFIRE_SYSTEM_TARGET_H
#define RBVP_COLDFIRE_SYSTEM_TARGET_H

#include "../system-target.h"
#include "rbvp-system.h"

/* The shared RBVP drivers keep the cache coherent with these. The caches stay
 * off here, so they do nothing. */
static inline void commit_dcache_range(const void *base, unsigned int size)
{
    (void)base;
    (void)size;
}

static inline void discard_dcache_range(const void *base, unsigned int size)
{
    (void)base;
    (void)size;
}

static inline void commit_discard_dcache_range(const void *base,
                                               unsigned int size)
{
    (void)base;
    (void)size;
}

#endif /* RBVP_COLDFIRE_SYSTEM_TARGET_H */
