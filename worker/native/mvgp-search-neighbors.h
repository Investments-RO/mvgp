#ifndef MVGP_SEARCH_NEIGHBORS_H
#define MVGP_SEARCH_NEIGHBORS_H

#include "mgen2.h"

typedef struct { uint16_t stop_multiple, target; } GpProtectionNeighbor;
typedef struct { GpNeighbor first, second; } GpExitPeriodPair;

static inline bool gp_exit_period_pairs_supported(const GpRule *rule)
{
    return rule->kind == GP_FORMULA || rule->kind == GP_CHANNEL;
}

size_t gp_robust_neighbor_choices(const GpGenome *genome, uint64_t step, unsigned int scale,
                                  bool adjust_entry, GpNeighbor *choices, size_t capacity);
size_t gp_robust_protection_choices(const GpGenome *genome, uint64_t step,
                                    GpProtectionNeighbor *choices, size_t capacity);
size_t gp_robust_exit_period_pairs(const GpGenome *genome, uint64_t step, unsigned int scale,
                                  GpExitPeriodPair *choices, size_t capacity);

#endif
