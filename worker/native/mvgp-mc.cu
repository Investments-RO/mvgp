#include "lab-monte-carlo-drawdown.h"

extern "C" __global__ void mvgp_monte_carlo_drawdowns(const int64_t *net, size_t count, int64_t deposit,
    const uint64_t *seeds, size_t rounds, unsigned flags, size_t block_size, int64_t *scratch,
    LabDrawdownWitness *shuffle, LabDrawdownWitness *blocks, unsigned *valid)
{
    const size_t round = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
    if(round >= rounds) return;

    uint64_t seed = seeds[round];
    bool ok = true;
    if(flags & LAB_MC_SHUFFLE) {
        LabTrialDrawdown shuffled = lab_mc_start(deposit);
        int64_t *sample = scratch + round * count;
        for(size_t index = 0; index < count; ++index) sample[index] = net[index];
        ok = lab_mc_shuffle(&shuffled, sample, count, &seed);
        shuffle[round] = shuffled.maximum;
    }
    if(ok && (flags & LAB_MC_BLOCKS)) {
        LabTrialDrawdown blocked = lab_mc_start(deposit);
        for(size_t index = 0; ok && index < count;) {
            const size_t offset = lab_mc_random_index(&seed, count);
            const size_t length = block_size < count - index ? block_size : count - index;
            ok = lab_mc_apply_block(&blocked, net, count, offset, length);
            index += length;
        }
        blocks[round] = blocked.maximum;
    }
    valid[round] = ok;
}
