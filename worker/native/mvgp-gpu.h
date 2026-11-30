#ifndef MVGP_GPU_H
#define MVGP_GPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mvgp-boost.h"

typedef struct {
    unsigned devices, slots, utilization, probes;
    uint64_t free_bytes, series, bars;
} MvgpGpuStatus;

bool mvgp_gpu_start(bool required);
void mvgp_gpu_stop(void);
void mvgp_gpu_set_compute_limit(unsigned int percent);
unsigned int mvgp_gpu_compute_limit(void);
MvgpGpuStatus mvgp_gpu_status(void);
bool mvgp_gpu_average(double *series, size_t count, size_t period);
const MvgpBoostBackend *mvgp_gpu_boost_backend(void);
bool mvgp_gpu_boost_predict(const MvgpBoostModel *model, const double *rows, size_t count, double *predictions);
struct LabDrawdownWitness;
bool mvgp_gpu_drawdown_rounds(const int64_t *net, size_t count, int64_t deposit, const uint64_t *seeds,
                             size_t rounds, bool shuffle, bool blocks, size_t block_size,
                             struct LabDrawdownWitness *shuffle_out, struct LabDrawdownWitness *blocks_out);

#endif
