#ifndef MGEN2_CPU_H
#define MGEN2_CPU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    struct Mgen2CpuSample *sample;
    double own, external, available;
    size_t limit;
    bool measured;
    unsigned gpu_nodes;
    bool gpu_probed;
    uint64_t cpu_samples, gpu_probes, last_gpu_ns;
} Mgen2CpuBudget;

size_t mgen2_cpu_limit(Mgen2CpuBudget *budget, size_t pool_capacity);
#if defined(MVGP) || defined(MVGP_FINAL_BUILD)
#include <pthread.h>

typedef struct {
    int cpu;
    bool memory_local, primary;
} MvgpCpu;

typedef struct {
    MvgpCpu *cpus;
    size_t count, cores, local_threads, local_cores, remote_threads, remote_cores;
    bool asymmetric;
} MvgpCpuTopology;

bool mvgp_cpu_topology_read(MvgpCpuTopology *topology);
void mvgp_cpu_topology_close(MvgpCpuTopology *topology);
int mvgp_cpu_start(pthread_t *thread, const MvgpCpu *cpu, void *(*work)(void *), void *context);
#endif
void mgen2_cpu_close(Mgen2CpuBudget *budget);

#endif
