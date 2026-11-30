#define _GNU_SOURCE
#include "mvgp-gpu.h"
#include "lab-monte-carlo-drawdown.h"

#include <cuda.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <nvml.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern const unsigned char mvgp_average_ptx[];

#define CUDA_API(X) \
    X(cuInit) X(cuDeviceGetCount) X(cuDeviceGet) X(cuDeviceGetAttribute) X(cuDeviceGetPCIBusId) \
    X(cuDevicePrimaryCtxRetain) X(cuDevicePrimaryCtxRelease) X(cuCtxSetCurrent) \
    X(cuModuleLoadData) X(cuModuleGetFunction) X(cuModuleUnload) X(cuMemGetInfo) \
    X(cuCtxGetStreamPriorityRange) X(cuStreamCreateWithPriority) X(cuStreamSynchronize) X(cuStreamDestroy) \
    X(cuEventCreate) X(cuEventRecord) X(cuEventElapsedTime) X(cuEventDestroy) \
    X(cuMemAlloc) X(cuMemFree) \
    X(cuMemAllocHost) X(cuMemFreeHost) X(cuMemcpyHtoDAsync) X(cuMemcpyDtoHAsync) X(cuLaunchKernel)
#define NVML_API(X) X(nvmlInit_v2) X(nvmlShutdown) X(nvmlDeviceGetHandleByPciBusId_v2) X(nvmlDeviceGetUtilizationRates)
#define DECLARE_API(name) static __typeof__(&name) call_##name;
CUDA_API(DECLARE_API)
NVML_API(DECLARE_API)
#undef DECLARE_API
#define API_SYMBOL_(name) #name
#define API_SYMBOL(name) API_SYMBOL_(name)

enum {
    SLOTS_PER_DEVICE = 4, GPU_BLOCK_SIZE = 256, BOOST_WARP_SIZE = 32,
    MIN_HISTOGRAM_ROWS = 1024, MAX_BOOST_GPU_BYTES = 256 * 1024 * 1024,
    MAX_MC_ROUNDS = 64, MAX_MC_INPUT_BYTES = 16 * 1024 * 1024
};

typedef struct {
    uint64_t gpu_bytes, host_bytes;
    pid_t owner;
    bool background;
} LeaseSlot;

typedef struct {
    CUdevice device;
    CUcontext context;
    CUmodule module;
    CUfunction kernel, histogram_tiles, reduce_histograms, boost_prediction, drawdowns;
    nvmlDevice_t nvml_handle;
    unsigned active, utilization;
    unsigned compute_active, compute_waiters;
    bool shared_memory, measured;
    uint64_t free_bytes, compute_ready_at;
    int lease_fd, query_fd;
    LeaseSlot *leases;
} Device;

typedef struct {
    Device *device;
    CUstream stream;
    CUevent compute_start, compute_end;
    CUdeviceptr data;
    unsigned char *host;
    uint64_t host_charge, compute_started_at;
    int slot;
    bool pending, compute_reserved, compute_measure, compute_timed;
} DeviceWork;

static pthread_mutex_t budget = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t compute_budget = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t compute_changed = PTHREAD_COND_INITIALIZER;
static unsigned int compute_limit = 100;
static Device *devices;
static MvgpGpuStatus status;
static uint64_t sampled_at, host_reserved;
static unsigned next_device;
static void *cuda, *nvml;
static bool nvml_started;

static uint64_t current_time_ns(void)
{
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

void mvgp_cuda_set_compute_limit(unsigned int percent)
{
    if(!percent || percent > 100) return;
    pthread_mutex_lock(&compute_budget);
    compute_limit = percent;
    if(percent == 100)
        for(unsigned int i = 0; i < status.devices; ++i) devices[i].compute_ready_at = 0;
    pthread_cond_broadcast(&compute_changed);
    pthread_mutex_unlock(&compute_budget);
}

static bool reserve_compute(DeviceWork *work, bool wait)
{
    Device *device = work->device;
    pthread_mutex_lock(&compute_budget);
    if(wait) device->compute_waiters++;
    for(;;) {
        const uint64_t now = current_time_ns();
        if(compute_limit == 100 || (now && !device->compute_active && now >= device->compute_ready_at &&
                                   (wait || !device->compute_waiters))) {
            if(wait) device->compute_waiters--;
            device->compute_active++;
            work->compute_reserved = true;
            work->compute_measure = compute_limit < 100;
            work->compute_started_at = now;
            pthread_mutex_unlock(&compute_budget);
            return true;
        }
        if(!wait || !now) break;
        int result;
        if(device->compute_active) result = pthread_cond_wait(&compute_changed, &compute_budget);
        else {
            const uint64_t next = device->compute_ready_at;
            const struct timespec deadline = {.tv_sec = (time_t)(next / UINT64_C(1000000000)),
                                              .tv_nsec = (long)(next % UINT64_C(1000000000))};
            result = pthread_cond_clockwait(&compute_changed, &compute_budget, CLOCK_MONOTONIC, &deadline);
        }
        if(result && result != ETIMEDOUT) break;
    }
    if(wait) device->compute_waiters--;
    pthread_mutex_unlock(&compute_budget);
    return false;
}

static void mark_compute_start(DeviceWork *work)
{
    if(!work->compute_measure) return;
    if(!work->compute_start && call_cuEventCreate(&work->compute_start, CU_EVENT_DEFAULT) != CUDA_SUCCESS)
        work->compute_start = NULL;
    if(!work->compute_end && call_cuEventCreate(&work->compute_end, CU_EVENT_DEFAULT) != CUDA_SUCCESS)
        work->compute_end = NULL;
    work->compute_timed = work->compute_start && work->compute_end &&
        call_cuEventRecord(work->compute_start, work->stream) == CUDA_SUCCESS;
}

static void mark_compute_end(DeviceWork *work)
{
    if(work->compute_timed && call_cuEventRecord(work->compute_end, work->stream) != CUDA_SUCCESS)
        work->compute_timed = false;
}

static void release_compute(DeviceWork *work, bool synchronized)
{
    if(!work->compute_reserved) return;
    Device *device = work->device;
    const uint64_t now = current_time_ns();
    uint64_t elapsed = work->compute_started_at && now > work->compute_started_at ? now - work->compute_started_at : 0;
    float milliseconds;
    if(synchronized && work->compute_timed &&
       call_cuEventElapsedTime(&milliseconds, work->compute_start, work->compute_end) == CUDA_SUCCESS) {
        const double nanoseconds = (double)milliseconds * 1000000;
        if(nanoseconds > 0 && nanoseconds < 0x1p64) {
            const uint64_t whole = (uint64_t)nanoseconds;
            elapsed = whole + (nanoseconds > whole);
        }
    }
    pthread_mutex_lock(&compute_budget);
    if(compute_limit < 100 && elapsed) {
        const unsigned __int128 delay = ((unsigned __int128)elapsed * (100 - compute_limit) + compute_limit - 1) /
            compute_limit;
        const uint64_t ready = now > device->compute_ready_at ? now : device->compute_ready_at;
        device->compute_ready_at = delay > UINT64_MAX - ready ? UINT64_MAX : ready + (uint64_t)delay;
    }
    device->compute_active--;
    work->compute_reserved = work->compute_measure = work->compute_timed = false;
    pthread_cond_broadcast(&compute_changed);
    pthread_mutex_unlock(&compute_budget);
}

static void close_leases(Device *device)
{
    if(device->leases) munmap(device->leases, SLOTS_PER_DEVICE * sizeof(*device->leases));
    if(device->query_fd >= 0) close(device->query_fd);
    if(device->lease_fd >= 0) close(device->lease_fd);
}

static bool open_leases(Device *device, const char *pci)
{
    char path[96];
    const int length = snprintf(path, sizeof(path), "/dev/shm/mvgp-cuda-v1-%lu-%s",
                                (unsigned long)geteuid(), pci);
    if(length < 0 || (size_t)length >= sizeof(path)) return false;
    device->lease_fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if(device->lease_fd < 0 || flock(device->lease_fd, LOCK_EX)) return false;
    struct stat status_file, query_file;
    const size_t size = SLOTS_PER_DEVICE * sizeof(*device->leases);
    const bool initialized = fstat(device->lease_fd, &status_file) == 0 && S_ISREG(status_file.st_mode) &&
        status_file.st_uid == geteuid() && (status_file.st_mode & 0077) == 0 &&
        (status_file.st_size == (off_t)size || (status_file.st_size == 0 && ftruncate(device->lease_fd, (off_t)size) == 0));
    if(initialized) device->query_fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if(device->query_fd >= 0 && fstat(device->query_fd, &query_file) == 0 &&
       query_file.st_dev == status_file.st_dev && query_file.st_ino == status_file.st_ino) {
        void *mapping = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, device->lease_fd, 0);
        if(mapping != MAP_FAILED) device->leases = mapping;
    }
    (void)flock(device->lease_fd, LOCK_UN);
    return device->leases != NULL;
}

static struct flock slot_lock(int slot, short type)
{
    return (struct flock){.l_type = type, .l_whence = SEEK_SET, .l_start = slot, .l_len = 1};
}

static void sample(void)
{
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC, &now)) return;
    const uint64_t stamp = (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
    if(sampled_at && stamp - sampled_at < UINT64_C(500000000)) return;
    sampled_at = stamp;
    status.probes++;
    status.slots = status.utilization = 0;
    status.free_bytes = 0;
    unsigned measured = 0;
    for(unsigned i = 0; i < status.devices; i++) {
        Device *device = &devices[i];
        size_t free_bytes = 0, total_bytes = 0;
        nvmlUtilization_t load;
        device->measured = call_cuCtxSetCurrent(device->context) == CUDA_SUCCESS &&
            call_cuMemGetInfo(&free_bytes, &total_bytes) == CUDA_SUCCESS &&
            call_nvmlDeviceGetUtilizationRates(device->nvml_handle, &load) == NVML_SUCCESS;
        if(!device->measured) continue;
        device->utilization = load.gpu;
        device->free_bytes = free_bytes;
        status.slots += device->utilization < 95 ? SLOTS_PER_DEVICE : device->active;
        status.utilization += device->utilization;
        status.free_bytes += free_bytes;
        measured++;
    }
    if(measured) status.utilization /= measured;
}

void mvgp_cuda_stop(void)
{
    for(unsigned i = 0; i < status.devices; i++) {
        Device *device = &devices[i];
        call_cuCtxSetCurrent(device->context);
        call_cuModuleUnload(device->module);
        call_cuDevicePrimaryCtxRelease(device->device);
        close_leases(device);
    }
    free(devices);
    devices = NULL;
    status = (MvgpGpuStatus){0};
    sampled_at = host_reserved = 0;
    next_device = 0;
    if(nvml_started) call_nvmlShutdown();
    if(nvml) dlclose(nvml);
    if(cuda) dlclose(cuda);
    nvml = cuda = NULL;
    nvml_started = false;
}

static bool open_driver(void)
{
    cuda = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    nvml = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if(!cuda || !nvml) return false;
#define LOAD_CUDA(name) if(!(call_##name = dlsym(cuda, API_SYMBOL(name)))) return false;
    CUDA_API(LOAD_CUDA)
#undef LOAD_CUDA
#define LOAD_NVML(name) if(!(call_##name = dlsym(nvml, API_SYMBOL(name)))) return false;
    NVML_API(LOAD_NVML)
#undef LOAD_NVML
    nvml_started = call_nvmlInit_v2() == NVML_SUCCESS;
    return nvml_started && call_cuInit(0) == CUDA_SUCCESS;
}

static bool open_device(Device *device, int ordinal)
{
    char pci[32];
    int integrated = 0, shared_page_tables = 0;
    if(call_cuDeviceGet(&device->device, ordinal) != CUDA_SUCCESS ||
       call_cuDeviceGetPCIBusId(pci, sizeof(pci), device->device) != CUDA_SUCCESS ||
       call_nvmlDeviceGetHandleByPciBusId_v2(pci, &device->nvml_handle) != NVML_SUCCESS ||
       call_cuDevicePrimaryCtxRetain(&device->context, device->device) != CUDA_SUCCESS) return false;
    if(call_cuCtxSetCurrent(device->context) == CUDA_SUCCESS &&
       call_cuModuleLoadData(&device->module, mvgp_average_ptx) == CUDA_SUCCESS &&
       call_cuModuleGetFunction(&device->kernel, device->module, "mvgp_average_series") == CUDA_SUCCESS &&
       call_cuModuleGetFunction(&device->histogram_tiles, device->module, "mvgp_boost_histogram_tiles") == CUDA_SUCCESS &&
       call_cuModuleGetFunction(&device->reduce_histograms, device->module, "mvgp_boost_reduce_histograms") == CUDA_SUCCESS &&
       call_cuModuleGetFunction(&device->boost_prediction, device->module, "mvgp_boost_predict_rows") == CUDA_SUCCESS &&
       call_cuModuleGetFunction(&device->drawdowns, device->module, "mvgp_monte_carlo_drawdowns") == CUDA_SUCCESS &&
       open_leases(device, pci)) {
        call_cuDeviceGetAttribute(&integrated, CU_DEVICE_ATTRIBUTE_INTEGRATED, device->device);
        call_cuDeviceGetAttribute(&shared_page_tables, CU_DEVICE_ATTRIBUTE_PAGEABLE_MEMORY_ACCESS_USES_HOST_PAGE_TABLES, device->device);
        device->shared_memory = integrated || shared_page_tables;
        return true;
    }
    close_leases(device);
    if(device->module) call_cuModuleUnload(device->module);
    call_cuDevicePrimaryCtxRelease(device->device);
    return false;
}

bool mvgp_cuda_start(void)
{
    int count = 0;
    if(open_driver() && call_cuDeviceGetCount(&count) == CUDA_SUCCESS && count > 0 &&
       (devices = calloc((size_t)count, sizeof(*devices)))) {
        for(int ordinal = 0; ordinal < count; ordinal++) {
            Device device = {.lease_fd = -1, .query_fd = -1};
            if(open_device(&device, ordinal)) devices[status.devices++] = device;
        }
        sample();
        if(status.devices && status.free_bytes) return true;
    }
    mvgp_cuda_stop();
    return false;
}

MvgpGpuStatus mvgp_cuda_status(void)
{
    pthread_mutex_lock(&budget);
    sample();
    const MvgpGpuStatus snapshot = status;
    pthread_mutex_unlock(&budget);
    return snapshot;
}

static int try_reserve(Device *device, uint64_t gpu_bytes, uint64_t host_charge,
                       uint64_t host_headroom, bool background)
{
    if(!device->measured || device->active >= SLOTS_PER_DEVICE || device->utilization >= 95 ||
       gpu_bytes > device->free_bytes || host_charge > host_headroom ||
       host_reserved > host_headroom - host_charge ||
       flock(device->lease_fd, LOCK_EX | LOCK_NB)) return -1;

    uint64_t available_gpu = device->free_bytes - gpu_bytes;
    uint64_t available_host = host_headroom - host_charge - host_reserved;
    int free_slot = -1;
    const pid_t owner = getpid();
    for(int i = 0; i < SLOTS_PER_DEVICE; ++i) {
        struct flock query = slot_lock(i, F_WRLCK);
        if(fcntl(device->query_fd, F_OFD_GETLK, &query) != 0) goto unavailable;
        if(query.l_type == F_UNLCK) {
            if(free_slot < 0) free_slot = i;
            continue;
        }
        const LeaseSlot lease = device->leases[i];
        if(lease.gpu_bytes > available_gpu || (background && lease.background)) goto unavailable;
        available_gpu -= lease.gpu_bytes;
        if(lease.owner != owner) {
            if(lease.host_bytes > available_host) goto unavailable;
            available_host -= lease.host_bytes;
        }
    }
    if(free_slot < 0) goto unavailable;
    struct flock lock = slot_lock(free_slot, F_WRLCK);
    if(fcntl(device->lease_fd, F_OFD_SETLK, &lock) != 0) goto unavailable;
    device->leases[free_slot] = (LeaseSlot){gpu_bytes, host_charge, owner, background};
    (void)flock(device->lease_fd, LOCK_UN);
    return free_slot;

unavailable:
    (void)flock(device->lease_fd, LOCK_UN);
    return -1;
}

static void release_work(DeviceWork *work)
{
    Device *device = work->device;
    if(!device) return;
    if((work->stream || work->host || work->data) && call_cuCtxSetCurrent(device->context) == CUDA_SUCCESS) {
        if(work->pending) release_compute(work, call_cuStreamSynchronize(work->stream) == CUDA_SUCCESS);
        if(work->compute_start) call_cuEventDestroy(work->compute_start);
        if(work->compute_end) call_cuEventDestroy(work->compute_end);
        if(work->host) call_cuMemFreeHost(work->host);
        if(work->data) call_cuMemFree(work->data);
        if(work->stream) call_cuStreamDestroy(work->stream);
    }
    release_compute(work, false);
    pthread_mutex_lock(&budget);
    struct flock unlock = slot_lock(work->slot, F_UNLCK);
    (void)fcntl(device->lease_fd, F_OFD_SETLK, &unlock);
    device->active--;
    host_reserved -= work->host_charge;
    pthread_mutex_unlock(&budget);
    *work = (DeviceWork){0};
}

static bool synchronize(DeviceWork *work)
{
    const bool ok = call_cuStreamSynchronize(work->stream) == CUDA_SUCCESS;
    release_compute(work, ok);
    work->pending = false;
    return ok;
}

static bool prepare_work(DeviceWork *work, size_t gpu_bytes, size_t pinned_bytes, uint64_t host_headroom,
                         bool background)
{
    pthread_mutex_lock(&budget);
    sample();
    for(unsigned offset = 0; offset < status.devices; ++offset) {
        const unsigned i = (next_device + offset) % status.devices;
        Device *device = &devices[i];
        const uint64_t host_charge = pinned_bytes + (device->shared_memory ? gpu_bytes : 0);
        const int slot = try_reserve(device, gpu_bytes, host_charge, host_headroom, background);
        if(slot < 0) continue;
        *work = (DeviceWork){.device = device, .host_charge = host_charge, .slot = slot};
        device->active++;
        host_reserved += host_charge;
        next_device = (i + 1) % status.devices;
        break;
    }
    pthread_mutex_unlock(&budget);
    if(!work->device) return false;
    if(!background && !reserve_compute(work, false)) {
        release_work(work);
        return false;
    }

    int least = 0, greatest = 0;
    if(call_cuCtxSetCurrent(work->device->context) == CUDA_SUCCESS &&
       call_cuCtxGetStreamPriorityRange(&least, &greatest) == CUDA_SUCCESS &&
       call_cuStreamCreateWithPriority(&work->stream, CU_STREAM_NON_BLOCKING, background ? least : greatest) == CUDA_SUCCESS &&
       call_cuMemAlloc(&work->data, gpu_bytes) == CUDA_SUCCESS &&
       call_cuMemAllocHost((void **)&work->host, pinned_bytes) == CUDA_SUCCESS) {
        return true;
    }
    release_work(work);
    return false;
}

bool mvgp_cuda_average(double *series, size_t count, size_t period, uint64_t host_headroom)
{
    if(!series || !count || count > SIZE_MAX / sizeof(*series) / 3 ||
       1 + (count - 1) / GPU_BLOCK_SIZE > INT32_MAX) return false;
    const size_t bytes = count * sizeof(*series);
    DeviceWork work = {0};
    if(!prepare_work(&work, 2 * bytes, bytes, host_headroom, false)) return false;
    CUdeviceptr input = work.data;
    CUdeviceptr result = input + bytes;
    void *arguments[] = {&input, &result, &count, &period};
    const unsigned blocks = (unsigned)(1 + (count - 1) / GPU_BLOCK_SIZE);
    memcpy(work.host, series, bytes);
    work.pending = true;
    bool submitted = call_cuMemcpyHtoDAsync(input, work.host, bytes, work.stream) == CUDA_SUCCESS;
    if(submitted) {
        mark_compute_start(&work);
        submitted = call_cuLaunchKernel(work.device->kernel, blocks, 1, 1, GPU_BLOCK_SIZE, 1, 1, 0,
                                       work.stream, arguments, NULL) == CUDA_SUCCESS;
        mark_compute_end(&work);
    }
    if(submitted) submitted = call_cuMemcpyDtoHAsync(work.host, result, bytes, work.stream) == CUDA_SUCCESS;
    const bool ok = synchronize(&work) && submitted;
    if(ok) memcpy(series, work.host, bytes);
    release_work(&work);
    if(ok) {
        pthread_mutex_lock(&budget);
        status.series++;
        status.bars += count;
        pthread_mutex_unlock(&budget);
    }
    return ok;
}

static size_t take_region(size_t *offset, size_t bytes)
{
    const size_t start = *offset;
    *offset += (bytes + 7) & ~(size_t)7;
    return start;
}

static size_t larger_size(size_t first, size_t second)
{
    return first > second ? first : second;
}

typedef struct {
    DeviceWork work;
    CUdeviceptr data, gradients, rows, tiles, histograms;
    size_t row_count, feature_count;
    unsigned slots;
    bool has_gradients;
} BoostTraining;

void *mvgp_cuda_boost_begin(const uint8_t *bins, size_t rows, size_t features, size_t max_bins,
                           uint64_t host_headroom)
{
    if(!bins || rows < MIN_HISTOGRAM_ROWS || rows > MVGP_BOOST_MAX_ROWS ||
       !features || features > MVGP_BOOST_MAX_FEATURES || !max_bins || max_bins > MVGP_BOOST_MAX_BINS) return NULL;
    const unsigned slots = (unsigned)max_bins + 1;
    const size_t data_bytes = rows * features * sizeof(*bins);
    const size_t gradient_bytes = rows * sizeof(double);
    const size_t row_bytes = rows * sizeof(uint32_t);
    const size_t histogram_bytes = features * slots * sizeof(MvgpBoostBin);
    const size_t tiles = 1 + (rows - 1) / GPU_BLOCK_SIZE;
    size_t total = 0;
    const size_t data = take_region(&total, data_bytes);
    const size_t gradients = take_region(&total, gradient_bytes);
    const size_t indices = take_region(&total, row_bytes);
    const size_t partial = take_region(&total, histogram_bytes * tiles);
    const size_t histograms = take_region(&total, histogram_bytes);
    const size_t pinned = larger_size(larger_size(data_bytes, gradient_bytes), larger_size(row_bytes, histogram_bytes));
    if(total > MAX_BOOST_GPU_BYTES) return NULL;
    BoostTraining *training = calloc(1, sizeof(*training));
    if(!training) return NULL;
    DeviceWork *work = &training->work;
    if(!prepare_work(work, total, pinned, host_headroom, true)) {
        free(training);
        return NULL;
    }
    training->row_count = rows;
    training->feature_count = features;
    training->slots = slots;
    training->data = work->data + data;
    training->gradients = work->data + gradients;
    training->rows = work->data + indices;
    training->tiles = work->data + partial;
    training->histograms = work->data + histograms;
    memcpy(work->host, bins, data_bytes);
    work->pending = true;
    if(call_cuMemcpyHtoDAsync(training->data, work->host, data_bytes, work->stream) == CUDA_SUCCESS &&
       synchronize(work)) return training;
    release_work(work);
    free(training);
    return NULL;
}

bool mvgp_cuda_boost_gradients(void *context, const double *gradient)
{
    BoostTraining *training = context;
    DeviceWork *work = &training->work;
    training->has_gradients = false;
    if(call_cuCtxSetCurrent(work->device->context) != CUDA_SUCCESS) return false;
    const size_t bytes = training->row_count * sizeof(*gradient);
    memcpy(work->host, gradient, bytes);
    work->pending = true;
    const bool submitted = call_cuMemcpyHtoDAsync(training->gradients, work->host, bytes, work->stream) == CUDA_SUCCESS;
    training->has_gradients = synchronize(work) && submitted;
    return training->has_gradients;
}

bool mvgp_cuda_boost_histogram(void *context, const uint32_t *rows, size_t count, MvgpBoostBin *bins)
{
    BoostTraining *training = context;
    DeviceWork *work = &training->work;
    if(!count || count > training->row_count || !training->has_gradients ||
       call_cuCtxSetCurrent(work->device->context) != CUDA_SUCCESS || !reserve_compute(work, true)) return false;
    const size_t row_bytes = count * sizeof(*rows);
    const unsigned features = (unsigned)training->feature_count;
    const size_t histogram_bytes = (size_t)features * training->slots * sizeof(*bins);
    unsigned tile_count = (unsigned)(1 + (count - 1) / GPU_BLOCK_SIZE);
    const unsigned shared_bytes = training->slots * (GPU_BLOCK_SIZE / BOOST_WARP_SIZE) * sizeof(*bins);
    void *build[] = {&training->data, &training->row_count, &training->gradients, &training->rows, &count,
                     &training->slots, &training->tiles};
    void *reduce[] = {&training->tiles, &tile_count, &training->slots, &training->histograms};
    memcpy(work->host, rows, row_bytes);
    work->pending = true;
    bool submitted = call_cuMemcpyHtoDAsync(training->rows, work->host, row_bytes, work->stream) == CUDA_SUCCESS;
    if(submitted) {
        mark_compute_start(work);
        submitted = call_cuLaunchKernel(work->device->histogram_tiles, features, tile_count, 1, GPU_BLOCK_SIZE, 1, 1,
                                       shared_bytes, work->stream, build, NULL) == CUDA_SUCCESS &&
            call_cuLaunchKernel(work->device->reduce_histograms, features, 1, 1, training->slots, 1, 1,
                               0, work->stream, reduce, NULL) == CUDA_SUCCESS;
        mark_compute_end(work);
    }
    if(submitted) submitted = call_cuMemcpyDtoHAsync(work->host, training->histograms, histogram_bytes,
                                                    work->stream) == CUDA_SUCCESS;
    if(!synchronize(work) || !submitted) {
        training->has_gradients = false;
        return false;
    }
    memcpy(bins, work->host, histogram_bytes);
    return true;
}

void mvgp_cuda_boost_end(void *context)
{
    BoostTraining *training = context;
    release_work(&training->work);
    free(training);
}

bool mvgp_cuda_boost_predict(const MvgpBoostModel *model, const double *rows, size_t count,
                            double *predictions, uint64_t host_headroom)
{
    const size_t max_nodes = MVGP_BOOST_MAX_ROUNDS * ((1u << (MVGP_BOOST_MAX_DEPTH + 1)) - 1);
    if(!model || !rows || !predictions || !count || count > MVGP_BOOST_MAX_ROWS ||
       !model->features || model->features > MVGP_BOOST_MAX_FEATURES ||
       !model->trees || model->trees > MVGP_BOOST_MAX_ROUNDS || !model->roots ||
       !model->nodes || model->nodes > max_nodes || !model->tree) return false;
    const size_t row_bytes = count * model->features * sizeof(*rows);
    const size_t root_bytes = model->trees * sizeof(*model->roots);
    const size_t node_bytes = model->nodes * sizeof(*model->tree);
    const size_t result_bytes = count * sizeof(*predictions);
    size_t total = 0;
    const size_t row_offset = take_region(&total, row_bytes);
    const size_t root_offset = take_region(&total, root_bytes);
    const size_t node_offset = take_region(&total, node_bytes);
    const size_t result_offset = take_region(&total, result_bytes);
    DeviceWork work = {0};
    if(!prepare_work(&work, total, total, host_headroom, false)) return false;

    memset(work.host, 0, result_offset);
    memcpy(work.host + row_offset, rows, row_bytes);
    memcpy(work.host + root_offset, model->roots, root_bytes);
    memcpy(work.host + node_offset, model->tree, node_bytes);
    CUdeviceptr input = work.data + row_offset, roots = work.data + root_offset;
    CUdeviceptr nodes = work.data + node_offset, result = work.data + result_offset;
    unsigned features = model->features, tree_count = model->trees, node_count = model->nodes;
    double base_score = model->base_score;
    void *arguments[] = {&input, &count, &features, &roots, &tree_count, &nodes, &node_count, &base_score, &result};
    const unsigned blocks = (unsigned)(1 + (count - 1) / GPU_BLOCK_SIZE);
    work.pending = true;
    bool submitted = call_cuMemcpyHtoDAsync(work.data, work.host, result_offset, work.stream) == CUDA_SUCCESS;
    if(submitted) {
        mark_compute_start(&work);
        submitted = call_cuLaunchKernel(work.device->boost_prediction, blocks, 1, 1, GPU_BLOCK_SIZE, 1, 1, 0,
                                       work.stream, arguments, NULL) == CUDA_SUCCESS;
        mark_compute_end(&work);
    }
    if(submitted) submitted = call_cuMemcpyDtoHAsync(work.host + result_offset, result, result_bytes,
                                                    work.stream) == CUDA_SUCCESS;
    bool ok = synchronize(&work) && submitted;
    const double *scores = (const double *)(work.host + result_offset);
    for(size_t i = 0; ok && i < count; ++i) ok = isfinite(scores[i]);
    if(ok) memcpy(predictions, scores, result_bytes);
    release_work(&work);
    return ok;
}

bool mvgp_cuda_drawdown_extrema(const int64_t *net, size_t count, int64_t deposit, const uint64_t *seeds,
                               size_t rounds, bool shuffle, bool blocks, size_t block_size,
                               LabDrawdownWitness *shuffle_out, LabDrawdownWitness *blocks_out, uint64_t host_headroom)
{
    if(!net || !count || !seeds || !rounds || rounds > MAX_MC_ROUNDS || (!shuffle && !blocks) ||
       deposit <= 0 || (shuffle && !shuffle_out) || (blocks && (!block_size || !blocks_out)) ||
       count > MAX_MC_INPUT_BYTES / sizeof(*net) / (shuffle ? rounds : 1)) return false;
    const size_t net_bytes = count * sizeof(*net);
    const size_t seed_bytes = rounds * sizeof(*seeds);
    const size_t result_bytes = rounds * sizeof(LabDrawdownWitness);
    const unsigned flags = (shuffle ? LAB_MC_SHUFFLE : 0u) | (blocks ? LAB_MC_BLOCKS : 0u);
    size_t total = 0;
    const size_t net_offset = take_region(&total, net_bytes);
    const size_t seed_offset = take_region(&total, seed_bytes);
    const size_t output_offset = total;
    const size_t shuffle_offset = take_region(&total, shuffle ? result_bytes : 0);
    const size_t block_offset = take_region(&total, blocks ? result_bytes : 0);
    const size_t valid_offset = take_region(&total, rounds * sizeof(unsigned));
    const size_t pinned = total;
    const size_t scratch_offset = take_region(&total, shuffle ? rounds * net_bytes : 0);
    DeviceWork work = {0};
    if(!prepare_work(&work, total, pinned, host_headroom, false)) return false;

    memcpy(work.host + net_offset, net, net_bytes);
    memcpy(work.host + seed_offset, seeds, seed_bytes);
    CUdeviceptr net_device = work.data + net_offset, seed_device = work.data + seed_offset;
    CUdeviceptr scratch = shuffle ? work.data + scratch_offset : 0;
    CUdeviceptr shuffle_device = shuffle ? work.data + shuffle_offset : 0;
    CUdeviceptr block_device = blocks ? work.data + block_offset : 0;
    CUdeviceptr valid_device = work.data + valid_offset;
    unsigned active = flags;
    void *arguments[] = {&net_device, &count, &deposit, &seed_device, &rounds, &active, &block_size, &scratch,
                         &shuffle_device, &block_device, &valid_device};
    work.pending = true;
    bool submitted = call_cuMemcpyHtoDAsync(work.data, work.host, output_offset, work.stream) == CUDA_SUCCESS;
    if(submitted) {
        mark_compute_start(&work);
        submitted = call_cuLaunchKernel(work.device->drawdowns, 1, 1, 1, (unsigned)rounds, 1, 1, 0,
                                       work.stream, arguments, NULL) == CUDA_SUCCESS;
        mark_compute_end(&work);
    }
    if(submitted) submitted = call_cuMemcpyDtoHAsync(work.host + output_offset, work.data + output_offset,
                                                    pinned - output_offset, work.stream) == CUDA_SUCCESS;
    bool ok = synchronize(&work) && submitted;
    const unsigned *valid = (const unsigned *)(work.host + valid_offset);
    for(size_t i = 0; ok && i < rounds; ++i) ok = valid[i] == 1;
    if(ok) {
        if(shuffle) memcpy(shuffle_out, work.host + shuffle_offset, result_bytes);
        if(blocks) memcpy(blocks_out, work.host + block_offset, result_bytes);
    }
    release_work(&work);
    return ok;
}
