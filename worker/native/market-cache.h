#ifndef STRATEGY_LAB_MARKET_CACHE_H
#define STRATEGY_LAB_MARKET_CACHE_H

#include "plan.h"
#include <stdio.h>
#include <sys/types.h>

typedef struct {
    char directory[4096];
    bool unified;
    uint64_t next_check, limit, working, trims;
    uint64_t host_total, host_available, host_trigger, host_target;
} LabMemoryPressure;

void lab_locate_memory_group(LabMemoryPressure *memory, bool include_ancestors);
void lab_read_host_memory(LabMemoryPressure *memory);
bool lab_read_group_memory(LabMemoryPressure *memory);
#if defined(MGEN4_CPU) || defined(MVGP)
bool lab_cache_start_cpu_budget(bool final_executor);
#endif
#ifdef MVGP
void lab_cache_set_host_indicator_limit(size_t max_bytes);
void lab_cache_set_host_snapshot_limit(size_t max_bytes);
uint64_t lab_cache_resource_headroom(void);
#endif

typedef struct LabCachedMarket LabCachedMarket;
typedef struct LabCachedSignal LabCachedSignal;

typedef struct {
    uint64_t hits, builds, waits, evictions, restored, slice_hits;
    size_t bytes;
} LabSeriesCacheStats;

typedef struct {
    size_t used_bytes, budget_bytes;
    size_t effective_budget_bytes;
    uint64_t pressure_evictions, pressure_evicted_bytes;
    LabSeriesCacheStats atr, channel, formula, subexpression;
} LabGpCacheStats;

LabCachedMarket *lab_cache_acquire(const LabBar *source, size_t count, int period, dev_t device, ino_t inode, size_t offset);
bool lab_cache_set_signal_market(LabMarket market, size_t source_count, int period, dev_t device, ino_t inode);
const LabMarket *lab_cache_market(const LabCachedMarket *shared);
const uint8_t *lab_cache_hour_extrema_order(LabCachedMarket *shared, const LabBar *source);
void lab_cache_release(LabCachedMarket *shared);
LabCachedSignal *lab_cache_indicator(LabCachedMarket *shared, int period, bool entry);
LabCachedSignal *lab_cache_volatility(LabCachedMarket *shared, int period);
LabCachedSignal *lab_cache_atr_sma(LabCachedMarket *shared, int period);
LabCachedSignal *lab_cache_channel(LabCachedMarket *shared, int period, bool highest);
LabCachedSignal *lab_cache_formula(LabCachedMarket *shared, const void *key, size_t key_bytes, bool full_formula,
    bool cheap_on_first_use, bool finite_history,
    void (*build)(const LabMarket *, void *, double *), void *context);
LabGpCacheStats lab_cache_gp_stats(void);
void lab_cache_set_limit(size_t bytes);
void lab_cache_set_pressure_limit(size_t bytes);
typedef struct { uint64_t entries, bytes; int error; uint64_t read_entries, read_bytes; } GpSeriesSnapshot;
typedef bool (*LabSeriesWrite)(const void *data, size_t size, void *context);
typedef bool (*LabSeriesValues)(const void *data, size_t size, uint64_t previous_offset, void *context);
#ifdef MGEN4_CPU
GpSeriesSnapshot lab_cache_write_cpu_series(LabSeriesWrite write, LabSeriesValues values, void *context,
                                           uint64_t offset, dev_t device, ino_t inode);
#endif
typedef struct { void *base; size_t size, refs; } LabSeriesMapping;
void lab_series_mapping_release(LabSeriesMapping *mapping);
typedef struct {
    uint64_t remaining, offset;
    void *context;
    bool (*read)(void *context, void *target, size_t size);
    int (*verify)(void *context);
    LabSeriesMapping *mapping;
    bool (*borrow)(void *context, size_t bytes, void **values);
} LabSeriesReader;
GpSeriesSnapshot lab_cache_write_gp_series(LabSeriesWrite write, void *context, uint64_t offset, dev_t device, ino_t inode);
GpSeriesSnapshot lab_cache_read_gp_series(LabSeriesReader *reader, unsigned int version, const LabBar *bars,
                                          size_t count, dev_t device, ino_t inode);
const double *lab_cache_values(const LabCachedSignal *indicator);
const double *lab_cache_window_values(const LabCachedSignal *indicator, const LabCachedMarket *window);
const size_t *lab_cache_entries(const LabCachedSignal *indicator);
const unsigned char *lab_cache_exits(const LabCachedSignal *indicator);
void lab_cache_release_indicator(LabCachedSignal *indicator);
void lab_cache_clear(void);

#endif
