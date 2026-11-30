#include <cuda_runtime.h>
#include <float.h>
#include <math.h>
#include <stddef.h>

#include "mvgp-boost.h"

extern "C" __global__ void mvgp_average_series(const double *input, double *output, size_t count, size_t period)
{
    const size_t row = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
    if(row >= count) return;
    double value = DBL_MAX;
    if(row + 1 >= period) {
        const double *window = input + row + 1 - period;
        double mean = 0;
        size_t i = 0;
        for(; i < period && window[i] != DBL_MAX && isfinite(window[i]); i++)
            mean += (window[i] - mean) / (double)(i + 1);
        if(i == period && isfinite(mean)) value = mean;
    }
    output[row] = value;
}

enum { HISTOGRAM_ROWS = 256, CUDA_WARP_SIZE = 32 };

extern "C" __global__ void mvgp_boost_histogram_tiles(const uint8_t *features, size_t feature_stride,
                                                      const double *gradients, const uint32_t *rows,
                                                      size_t count, unsigned slots, MvgpBoostBin *tiles)
{
    extern __shared__ MvgpBoostBin warp_histograms[];
    __shared__ double row_gradients[HISTOGRAM_ROWS];
    const unsigned lane = threadIdx.x % CUDA_WARP_SIZE;
    const unsigned warp = threadIdx.x / CUDA_WARP_SIZE;
    const size_t feature = blockIdx.x;
    const size_t index = (size_t)blockIdx.y * HISTOGRAM_ROWS + threadIdx.x;
    unsigned bin = UINT32_MAX;
    if(index < count) {
        const size_t row = rows[index];
        const uint8_t value = features[feature * feature_stride + row];
        bin = value == UINT8_MAX ? slots - 1 : value;
        row_gradients[threadIdx.x] = gradients[row];
    }
    for(unsigned i = threadIdx.x; i < slots * (HISTOGRAM_ROWS / CUDA_WARP_SIZE); i += blockDim.x) {
        warp_histograms[i].gradient = 0.0;
        warp_histograms[i].count = 0;
    }
    __syncthreads();
    const unsigned peers = __match_any_sync(UINT32_MAX, bin);
    if(index < count && lane == (unsigned)(__ffs(peers) - 1)) {
        double sum = 0.0;
        for(unsigned remaining = peers; remaining; remaining &= remaining - 1)
            sum += row_gradients[warp * CUDA_WARP_SIZE + (unsigned)(__ffs(remaining) - 1)];
        warp_histograms[warp * slots + bin].gradient = sum;
        warp_histograms[warp * slots + bin].count = (uint64_t)__popc(peers);
    }
    __syncthreads();
    if(threadIdx.x < slots) {
        MvgpBoostBin sum = {0.0, 0};
        for(unsigned i = 0; i < HISTOGRAM_ROWS / CUDA_WARP_SIZE; ++i) {
            const MvgpBoostBin partial = warp_histograms[i * slots + threadIdx.x];
            sum.gradient += partial.gradient;
            sum.count += partial.count;
        }
        tiles[(feature * gridDim.y + blockIdx.y) * slots + threadIdx.x] = sum;
    }
}

extern "C" __global__ void mvgp_boost_reduce_histograms(const MvgpBoostBin *tiles, unsigned tile_count,
                                                        unsigned slots, MvgpBoostBin *histograms)
{
    const unsigned feature = blockIdx.x;
    const unsigned bin = threadIdx.x;
    if(bin >= slots) return;
    MvgpBoostBin sum = {0.0, 0};
    for(unsigned tile = 0; tile < tile_count; ++tile) {
        const MvgpBoostBin partial = tiles[((size_t)feature * tile_count + tile) * slots + bin];
        sum.gradient += partial.gradient;
        sum.count += partial.count;
    }
    histograms[(size_t)feature * slots + bin] = sum;
}

extern "C" __global__ void mvgp_boost_predict_rows(const double *rows, size_t count, unsigned features,
                                                  const uint32_t *roots, unsigned tree_count,
                                                  const MvgpBoostNode *nodes, unsigned node_count,
                                                  double base_score, double *predictions)
{
    const size_t index = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
    if(index >= count) return;
    const double *row = rows + index * features;
    double score = base_score;
    for(unsigned tree = 0; tree < tree_count; ++tree) {
        uint32_t node = roots[tree];
        bool leaf = false;
        for(unsigned depth = 0; depth <= MVGP_BOOST_MAX_DEPTH && node < node_count; ++depth) {
            const MvgpBoostNode *current = &nodes[node];
            if(current->feature == UINT32_MAX) {
                score += current->value;
                leaf = true;
                break;
            }
            if(current->feature >= features) break;
            const double value = row[current->feature];
            const bool left = isnan(value) ? current->missing_left != 0 : value < current->value;
            node = left ? current->left : current->right;
        }
        if(!leaf) {
            predictions[index] = nan("");
            return;
        }
    }
    predictions[index] = score;
}

#include "mvgp-mc.cu"
