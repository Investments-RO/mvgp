#ifndef LAB_MONTE_CARLO_DRAWDOWN_H
#define LAB_MONTE_CARLO_DRAWDOWN_H

#include "lab.h"

#ifdef __CUDACC__
#define LAB_MC_INLINE static __device__ __forceinline__
#else
#define LAB_MC_INLINE static inline
#endif

#define LAB_MC_RANDOM_STEP UINT64_C(0x9e3779b97f4a7c15)

enum { LAB_MC_SHUFFLE = 1, LAB_MC_BLOCKS = 2 };

typedef struct {
    int64_t equity, peak;
    LabDrawdownWitness maximum;
} LabTrialDrawdown;

LAB_MC_INLINE LabTrialDrawdown lab_mc_start(int64_t deposit)
{
    LabTrialDrawdown trial = {deposit, deposit, {deposit, deposit}};
    return trial;
}

LAB_MC_INLINE uint64_t lab_mc_next_random(uint64_t *state)
{
    uint64_t value = (*state += LAB_MC_RANDOM_STEP);
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

LAB_MC_INLINE size_t lab_mc_random_index(uint64_t *state, size_t length)
{
    const uint64_t bound = length;
    const uint64_t minimum = (UINT64_C(0) - bound) % bound;
    uint64_t value;
    do {
        value = lab_mc_next_random(state);
    } while(value < minimum);
    return (size_t)(value % bound);
}

LAB_MC_INLINE bool lab_mc_apply_profit(LabTrialDrawdown *drawdown, int64_t units)
{
    if(!lab_money_add(&drawdown->equity, units)) return false;
    if(drawdown->equity >= drawdown->peak) drawdown->peak = drawdown->equity;
    else lab_drawdown_record(&drawdown->maximum, drawdown->peak, drawdown->equity);
    return true;
}

LAB_MC_INLINE bool lab_mc_apply_block(LabTrialDrawdown *drawdown, const int64_t *net,
                                      size_t count, size_t offset, size_t length)
{
    for(size_t item = 0; item < length; ++item) {
        if(!lab_mc_apply_profit(drawdown, net[offset])) return false;
        if(++offset == count) offset = 0;
    }
    return true;
}

LAB_MC_INLINE bool lab_mc_shuffle(LabTrialDrawdown *drawdown, int64_t *sample, size_t count, uint64_t *seed)
{
    for(size_t left = count; left > 1; --left) {
        const size_t other = lab_mc_random_index(seed, left);
        const int64_t value = sample[left - 1];
        sample[left - 1] = sample[other];
        sample[other] = value;
    }
    for(size_t index = 0; index < count; ++index)
        if(!lab_mc_apply_profit(drawdown, sample[index])) return false;
    return true;
}

#undef LAB_MC_INLINE

#endif
