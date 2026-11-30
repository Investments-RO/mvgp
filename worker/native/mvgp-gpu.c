#define _GNU_SOURCE
#include "mvgp-gpu.h"
#include "market-cache.h"

#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>

static void *library;
static void (*stop_devices)(void);
static void (*set_device_compute_limit)(unsigned int);
static atomic_uint compute_limit_pct = 100;
static MvgpGpuStatus (*read_devices)(void);
static bool (*average)(double *, size_t, size_t, uint64_t);
static void *(*boost_begin)(const uint8_t *, size_t, size_t, size_t, uint64_t);
static bool (*boost_gradients)(void *, const double *);
static bool (*boost_histogram)(void *, const uint32_t *, size_t, MvgpBoostBin *);
static void (*boost_end)(void *);
static bool (*boost_predict)(const MvgpBoostModel *, const double *, size_t, double *, uint64_t);
static bool (*drawdown_rounds)(const int64_t *, size_t, int64_t, const uint64_t *, size_t, bool, bool, size_t,
                               struct LabDrawdownWitness *, struct LabDrawdownWitness *, uint64_t);
static MvgpBoostBackend boost_backend;
static void *begin_boost(const uint8_t *bins, size_t rows, size_t features, size_t max_bins);

void mvgp_gpu_set_compute_limit(unsigned int percent)
{
    if(!percent || percent > 100) return;
    if(set_device_compute_limit) set_device_compute_limit(percent);
    atomic_store_explicit(&compute_limit_pct, percent, memory_order_relaxed);
}

unsigned int mvgp_gpu_compute_limit(void)
{
    return atomic_load_explicit(&compute_limit_pct, memory_order_relaxed);
}

static uint64_t host_headroom(void)
{
#ifdef MVGP
    return lab_cache_resource_headroom();
#else
    LabMemoryPressure memory = {0};
    lab_read_host_memory(&memory);
    const uint64_t reserve = memory.host_total / 16;
    return memory.host_available > reserve ? memory.host_available - reserve : 0;
#endif
}

bool mvgp_gpu_start(bool required)
{
    library = dlopen("mvgp-cuda.so", RTLD_NOW | RTLD_LOCAL);
    if(!library) {
        if(required) fprintf(stderr, "mvGP CUDA: %s\n", dlerror());
        return !required;
    }
    bool (*start_devices)(void) = dlsym(library, "mvgp_cuda_start");
    stop_devices = dlsym(library, "mvgp_cuda_stop");
    set_device_compute_limit = dlsym(library, "mvgp_cuda_set_compute_limit");
    read_devices = dlsym(library, "mvgp_cuda_status");
    average = dlsym(library, "mvgp_cuda_average");
    boost_begin = dlsym(library, "mvgp_cuda_boost_begin");
    boost_gradients = dlsym(library, "mvgp_cuda_boost_gradients");
    boost_histogram = dlsym(library, "mvgp_cuda_boost_histogram");
    boost_end = dlsym(library, "mvgp_cuda_boost_end");
    boost_predict = dlsym(library, "mvgp_cuda_boost_predict");
    drawdown_rounds = dlsym(library, "mvgp_cuda_drawdown_extrema");
    if(boost_begin && boost_gradients && boost_histogram && boost_end)
        boost_backend = (MvgpBoostBackend){begin_boost, boost_gradients, boost_histogram, boost_end};
    if(!set_device_compute_limit) {
        const unsigned int limit = mvgp_gpu_compute_limit();
        fprintf(stderr, "mvGP CUDA module cannot enforce the configured GPU compute limit (%u%%).\n", limit);
        stop_devices = NULL;
        mvgp_gpu_stop();
        return !required && limit == 100;
    }
    if(start_devices && stop_devices && read_devices && average && start_devices()) {
        set_device_compute_limit(mvgp_gpu_compute_limit());
        return true;
    }
    stop_devices = NULL;
    mvgp_gpu_stop();
    if(required) fprintf(stderr, "mvGP CUDA devices could not be initialized\n");
    return !required;
}

void mvgp_gpu_stop(void)
{
    if(stop_devices) stop_devices();
    if(library) dlclose(library);
    library = NULL;
    read_devices = NULL;
    stop_devices = NULL;
    set_device_compute_limit = NULL;
    average = NULL;
    boost_begin = NULL;
    boost_gradients = NULL;
    boost_histogram = NULL;
    boost_end = NULL;
    boost_predict = NULL;
    drawdown_rounds = NULL;
    boost_backend = (MvgpBoostBackend){0};
}

MvgpGpuStatus mvgp_gpu_status(void)
{
    return read_devices ? read_devices() : (MvgpGpuStatus){0};
}

bool mvgp_gpu_average(double *series, size_t count, size_t period)
{
    return average && period >= 32 && count >= 4096 && count <= SIZE_MAX / sizeof(double) / 3 &&
        average(series, count, period, host_headroom());
}

static void *begin_boost(const uint8_t *bins, size_t rows, size_t features, size_t max_bins)
{
    return boost_begin(bins, rows, features, max_bins, host_headroom());
}

const MvgpBoostBackend *mvgp_gpu_boost_backend(void)
{
    return boost_backend.begin ? &boost_backend : NULL;
}

bool mvgp_gpu_boost_predict(const MvgpBoostModel *model, const double *rows, size_t count, double *predictions)
{
    return boost_predict && count >= 128 && boost_predict(model, rows, count, predictions, host_headroom());
}

bool mvgp_gpu_drawdown_rounds(const int64_t *net, size_t count, int64_t deposit, const uint64_t *seeds,
                             size_t rounds, bool shuffle, bool blocks, size_t block_size,
                             struct LabDrawdownWitness *shuffle_out, struct LabDrawdownWitness *blocks_out)
{
    return drawdown_rounds &&
        drawdown_rounds(net, count, deposit, seeds, rounds, shuffle, blocks, block_size,
                        shuffle_out, blocks_out, host_headroom());
}
