/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <stdint.h>
#include "Servreg.h"

/* The DSP router is the only writer. Readers on other threads need one
 * snapshot so UP can never be paired with the previous charger's generation. */
typedef struct { uint64_t value; } PianoChargerDomain;

static inline uint32_t piano_charger_domain_read(const PianoChargerDomain *domain, uint32_t *generation)
{
    const uint64_t value = __atomic_load_n(&domain->value, __ATOMIC_ACQUIRE);
    if (generation) *generation = (uint32_t)(value >> 32);
    return (uint32_t)value;
}

static inline int piano_charger_domain_update(PianoChargerDomain *domain, uint32_t state)
{
    uint32_t generation;
    const uint32_t previous = piano_charger_domain_read(domain, &generation);
    if (state == previous) return 0;
    if (state == SERVREG_STATE_UP) ++generation;
    __atomic_store_n(&domain->value, ((uint64_t)generation << 32) | state, __ATOMIC_RELEASE);
    return 1;
}

/* The caller holds the same router lock as the writer. Commit runs without
 * calling clients or taking either the router or the GLINK lock. */
static inline void piano_charger_domain_commit(const PianoChargerDomain *domain, uint32_t expected,
                                               void (*commit)(void *), void *ctx)
{
    uint32_t generation;
    if (piano_charger_domain_read(domain, &generation) == SERVREG_STATE_UP && generation == expected) commit(ctx);
}
