#define _POSIX_C_SOURCE 200809L
#include "market-cache.h"

#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef MVGP
#include <stdatomic.h>
#endif
#if defined(MGEN4_CPU) || defined(MVGP)
#include <malloc.h>
#include <signal.h>
#include <time.h>
#endif

typedef enum { BREAKOUT_ENTRY, BREAKOUT_EXIT, VOLATILITY, ATR_SMA, CHANNEL_HIGH, CHANNEL_LOW, FORMULA } SignalKind;
enum { INITIAL_SIGNAL_BUCKETS = 64 };

typedef struct {
    const void *key;
    size_t key_bytes;
    uint64_t hash;
    bool full_formula;
    void (*build)(const LabMarket *, void *, double *);
    void *context;
    bool cheap_on_first_use, finite_history;
} FormulaRequest;

struct LabCachedSignal {
    int period;
    uint8_t kind;
    bool preparing : 1, full_formula : 1, reused : 1, mapped : 1, restored : 1;
    size_t users;
    uint64_t last_used;
    size_t bytes;
    void *series;
    LabCachedSignal *next;
    LabCachedSignal *bucket_next, **market_link, **bucket_link;
    LabCachedSignal *idle_older, *idle_newer;
    LabCachedMarket *owner;
    uint64_t hash;
    size_t key_bytes;
    unsigned char key[];
};

struct LabCachedMarket {
    int period;
    bool preparing, preparing_extrema, restored_extrema, borrowed_bars;
    dev_t device;
    ino_t inode;
    size_t offset, source_count;
    uint8_t *extrema_order;
    uint64_t extrema_source_offset;
#ifdef MVGP
    _Atomic size_t users;
#else
    size_t users;
#endif
    uint64_t last_used;
    size_t bytes;
    LabMarket market;
    LabCachedSignal *signals;
    LabCachedSignal **buckets;
    size_t bucket_count, signal_count, active_signals;
    LabSeriesMapping *mapping;
    size_t mapped_signals,restored_signals;
    LabCachedMarket *next;
    uint64_t seen_formulas[1024];
};

static size_t cache_limit = 512u * 1024u * 1024u;
static size_t configured_limit = 512u * 1024u * 1024u;
#ifdef MVGP
static size_t host_indicator_limit, host_snapshot_limit;
static bool host_reclaim_pending;
#endif
static size_t cache_bytes;
static uint64_t use_clock;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t market_ready = PTHREAD_COND_INITIALIZER;
static LabCachedMarket *markets;
static LabGpCacheStats gp_stats;
static struct {
    LabMarket market;
    size_t source_count;
    int period;
    dev_t device;
    ino_t inode;
} hourly;

typedef struct {
    LabCachedSignal *oldest, *newest;
} IdleSignals;

static IdleSignals cold_signals, idle_signals;

static IdleSignals *idle_list(const LabCachedSignal *signal)
{
    return signal->kind == FORMULA && !signal->full_formula && !signal->reused ? &cold_signals : &idle_signals;
}

static void remove_idle(LabCachedSignal *signal)
{
    IdleSignals *list = idle_list(signal);
    if(signal->idle_older) signal->idle_older->idle_newer = signal->idle_newer;
    else list->oldest = signal->idle_newer;
    if(signal->idle_newer) signal->idle_newer->idle_older = signal->idle_older;
    else list->newest = signal->idle_older;
    signal->idle_older = signal->idle_newer = NULL;
}

static void append_idle(LabCachedSignal *signal)
{
    IdleSignals *list = idle_list(signal);
    signal->idle_older = list->newest;
    if(list->newest) list->newest->idle_newer = signal;
    else list->oldest = signal;
    list->newest = signal;
}

static LabSeriesCacheStats *series_stats(SignalKind kind, bool full_formula)
{
    if(kind == ATR_SMA) return &gp_stats.atr;
    if(kind == CHANNEL_HIGH || kind == CHANNEL_LOW) return &gp_stats.channel;
    if(kind == FORMULA) return full_formula ? &gp_stats.formula : &gp_stats.subexpression;
    return NULL;
}

void lab_series_mapping_release(LabSeriesMapping *mapping)
{
    if(mapping && __atomic_sub_fetch(&mapping->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        munmap(mapping->base, mapping->size);
        free(mapping);
    }
}

static void free_signal(LabCachedSignal *signal)
{
    if(!signal->users) remove_idle(signal);
    *signal->market_link = signal->next;
    if(signal->next) signal->next->market_link = signal->market_link;
    *signal->bucket_link = signal->bucket_next;
    if(signal->bucket_next) signal->bucket_next->bucket_link = signal->bucket_link;
    signal->owner->signal_count--;
    if(signal->restored) signal->owner->restored_signals--;
    cache_bytes -= signal->bytes;
    LabSeriesCacheStats *stats = series_stats(signal->kind, signal->full_formula);
    if(stats) {
        stats->bytes -= signal->bytes;
        stats->evictions++;
    }
    if(signal->mapped) {
        LabCachedMarket *market = signal->owner;
        LabSeriesMapping *mapping = market->mapping;
        if(--market->mapped_signals == 0) market->mapping = NULL;
        lab_series_mapping_release(mapping);
    } else free(signal->series);
    free(signal);
}

static void free_market(LabCachedMarket *shared)
{
    while(shared->signals) free_signal(shared->signals);
    free(shared->buckets);
    free(shared->extrema_order);
    if(!shared->borrowed_bars) {
        free(shared->market.bars);
        free(shared->market.offsets);
    }
    free(shared);
}

static void trim_inactive_under_pressure(size_t limit)
{
    while(cache_bytes > limit) {
        LabCachedSignal *signal = idle_signals.oldest;
        LabCachedSignal *cold = cold_signals.oldest;
        if(cold && (!signal || cold->last_used < signal->last_used)) signal = cold;
        if(!signal) break;
        gp_stats.pressure_evicted_bytes += signal->bytes;
        gp_stats.pressure_evictions++;
        free_signal(signal);
    }
}

static void trim_to(size_t limit)
{
    if(cache_limit < configured_limit) trim_inactive_under_pressure(limit);
    while(cache_bytes > limit) {
        if(cold_signals.oldest) {
            free_signal(cold_signals.oldest);
            continue;
        }
        LabCachedMarket **market = NULL;
        LabCachedSignal *signal = idle_signals.oldest;
        uint64_t oldest = signal ? signal->last_used : UINT64_MAX;
        for(LabCachedMarket **item = &markets; *item; item = &(*item)->next) {
            if(!(*item)->users && !(*item)->active_signals && (*item)->last_used < oldest) {
                market = item;
                oldest = (*item)->last_used;
            }
        }
        if(market) {
            LabCachedMarket *removed = *market;
            *market = removed->next;
            cache_bytes -= removed->bytes;
            free_market(removed);
        } else if(signal) free_signal(signal);
        else break;
    }
}

static uint64_t memory_value(const char *directory, const char *name)
{
    char path[sizeof(((LabMemoryPressure *)0)->directory) + 32];
    int length = snprintf(path, sizeof(path), "%s/%s", directory, name);
    if(length < 0 || (size_t)length >= sizeof(path)) return 0;
    FILE *file = fopen(path, "r");
    uint64_t value = 0;
    if(file) {
        if(fscanf(file, "%" SCNu64, &value) != 1) value = 0;
        fclose(file);
    }
    return value;
}

void lab_locate_memory_group(LabMemoryPressure *memory, bool include_ancestors)
{
    FILE *groups = fopen("/proc/self/cgroup", "r");
    if(!groups) return;
    char line[sizeof(memory->directory) + 256];
    while(fgets(line, sizeof(line), groups)) {
        char *controllers = strchr(line, ':');
        if(!controllers) continue;
        char *group = strchr(++controllers, ':');
        if(!group || group[1] != '/') continue;
        *group++ = '\0';
        bool unified = *controllers == '\0';
        if(!unified && strcmp(controllers, "memory") != 0) continue;
        group[strcspn(group, "\n")] = '\0';
        int length = snprintf(memory->directory, sizeof(memory->directory), "%s%s",
                              unified ? "/sys/fs/cgroup" : "/sys/fs/cgroup/memory", group);
        if(length < 0 || (size_t)length >= sizeof(memory->directory)) continue;
        uint64_t limit = memory_value(memory->directory, unified ? "memory.max" : "memory.limit_in_bytes");
        if(!include_ancestors && (!limit || limit >= INT64_MAX / 2)) continue;
        memory->unified = unified;
        memory->limit = limit;
        break;
    }
    fclose(groups);
}

static uint64_t memory_percent(uint64_t bytes, unsigned int percentage)
{
    return bytes / 100 * percentage + bytes % 100 * percentage / 100;
}

void lab_read_host_memory(LabMemoryPressure *memory)
{
    memory->host_total = 0;
    FILE *file = fopen("/proc/meminfo", "r");
    if(!file) return;
    uint64_t total = 0, available = UINT64_MAX;
    char line[256];
    while((!total || available == UINT64_MAX) && fgets(line, sizeof(line), file)) {
        if(strncmp(line, "MemTotal:", 9) == 0) sscanf(line + 9, "%" SCNu64, &total);
        else if(strncmp(line, "MemAvailable:", 13) == 0) sscanf(line + 13, "%" SCNu64, &available);
    }
    fclose(file);
    if(!total || total > UINT64_MAX / 1024 || available > total) return;
    memory->host_total = total * 1024;
    memory->host_available = available * 1024;
    memory->host_trigger = memory_percent(memory->host_total, 8);
    memory->host_target = memory_percent(memory->host_total, 12);
}

bool lab_read_group_memory(LabMemoryPressure *memory)
{
    memory->working = 0;
    uint64_t bound = memory_value(memory->directory, memory->unified ? "memory.max" : "memory.limit_in_bytes");
#if defined(MGEN4_CPU) || defined(MVGP)
    if(memory->unified) {
        const uint64_t high = memory_value(memory->directory, "memory.high");
        if(high && (!bound || high < bound)) bound = high;
    }
#endif
    if(!bound || bound >= INT64_MAX / 2) return false;
    memory->limit = bound;
    uint64_t usage = memory_value(memory->directory, memory->unified ? "memory.current" : "memory.usage_in_bytes");
    if(!usage) return false;
    char path[sizeof(memory->directory) + sizeof("/memory.stat")];
    snprintf(path, sizeof(path), "%s/memory.stat", memory->directory);
    FILE *stats = fopen(path, "r");
    if(!stats) return false;
    char key[80];
    uint64_t value;
    while(fscanf(stats, "%79s %" SCNu64, key, &value) == 2) {
        if(strcmp(key, memory->unified ? "inactive_file" : "total_inactive_file") == 0) {
            usage = value < usage ? usage - value : 0;
            break;
        }
    }
    fclose(stats);
    memory->working = usage;
    return true;
}

static LabCachedMarket *find_market(int period, dev_t device, ino_t inode, size_t offset, size_t count)
{
    for(LabCachedMarket *item = markets; item; item = item->next) {
        if(item->period == period && item->device == device && item->inode == inode
            && item->offset == offset && item->source_count == count) return item;
    }
    return NULL;
}

bool lab_cache_set_signal_market(LabMarket market, size_t source_count, int period, dev_t device, ino_t inode)
{
    if(period == 60 && (!source_count || market.count != source_count || !market.bars || !market.offsets))
        return false;
    pthread_mutex_lock(&cache_lock);
    const bool available = !markets && !hourly.period;
    if(available) {
        hourly.market = market;
        if(period == 60) cache_bytes += market.count * sizeof(*market.offsets);
        hourly.period = period;
        hourly.source_count = source_count;
        hourly.device = device;
        hourly.inode = inode;
    }
    pthread_mutex_unlock(&cache_lock);
    return available;
}

static size_t find_hour_offset(size_t offset)
{
    size_t first = 0, last = hourly.market.count;
    while(first < last) {
        const size_t middle = first + (last - first) / 2;
        if(hourly.market.offsets[middle] < offset) first = middle + 1;
        else last = middle;
    }
    return first;
}

static bool copy_hourly_window(size_t offset, size_t count, LabMarket *market)
{
    const size_t start = offset / sizeof(LabBar);
    if(offset % sizeof(LabBar) || start >= hourly.source_count || count > hourly.source_count - start)
        return false;
    const size_t end = start + count;
    const size_t first_hour = find_hour_offset(start), last_hour = find_hour_offset(end);
    if(first_hour >= last_hour || hourly.market.offsets[first_hour] != start ||
       (end < hourly.source_count && (last_hour == hourly.market.count || hourly.market.offsets[last_hour] != end)))
        return false;
    const size_t rows = last_hour - first_hour;
    LabMarket slice = { .bars = malloc(rows * sizeof(*slice.bars)),
                        .offsets = malloc(rows * sizeof(*slice.offsets)), .count = rows };
    if(!slice.bars || !slice.offsets) {
        free(slice.bars);
        free(slice.offsets);
        return false;
    }
    memcpy(slice.bars, hourly.market.bars + first_hour, rows * sizeof(*slice.bars));
    for(size_t i = 0; i < rows; i++) slice.offsets[i] = hourly.market.offsets[first_hour + i] - start;
    *market = slice;
    return true;
}

LabCachedMarket *lab_cache_acquire(const LabBar *source, size_t count, int period, dev_t device, ino_t inode, size_t offset)
{
    pthread_mutex_lock(&cache_lock);
    LabCachedMarket *shared = find_market(period, device, inode, offset, count);
    if(shared) {
        shared->users++;
        while(shared->preparing) pthread_cond_wait(&market_ready, &cache_lock);
        if(shared->market.bars) shared->last_used = ++use_clock;
        else {
            if(--shared->users == 0) free_market(shared);
            shared = NULL;
        }
        pthread_mutex_unlock(&cache_lock);
        return shared;
    }

    shared = calloc(1, sizeof(*shared));
    if(shared) shared->buckets = calloc(INITIAL_SIGNAL_BUCKETS, sizeof(*shared->buckets));
    if(!shared || !shared->buckets) {
        free(shared);
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    shared->bucket_count = INITIAL_SIGNAL_BUCKETS;
    shared->period = period;
    shared->device = device;
    shared->inode = inode;
    shared->offset = offset;
    shared->source_count = count;
    shared->preparing = true;
#ifdef MVGP
    atomic_init(&shared->users, 1);
#else
    shared->users = 1;
#endif
    shared->next = markets;
    markets = shared;
    const bool same_source = period == hourly.period && device == hourly.device && inode == hourly.inode;
    const bool external_hourly = same_source && period == 3600 && hourly.market.bars;
    const size_t first = offset / sizeof(*source);
    shared->borrowed_bars = same_source && period == 60 && offset % sizeof(*source) == 0 &&
        first < hourly.market.count && count && count <= hourly.market.count - first && source == hourly.market.bars + first;
    if(shared->borrowed_bars)
        shared->market = (LabMarket){.bars = hourly.market.bars + first, .offsets = hourly.market.offsets, .count = count};
    pthread_mutex_unlock(&cache_lock);

    const bool prepared = shared->borrowed_bars || (external_hourly ? copy_hourly_window(offset, count, &shared->market)
                                         : lab_prepare_market(source, count, period, &shared->market));
    pthread_mutex_lock(&cache_lock);
    shared->preparing = false;
    if(prepared) {
        const size_t capacity = shared->borrowed_bars ? 0 : external_hourly ? shared->market.count : lab_market_capacity(source, count, period);
        shared->bytes = sizeof(*shared) + shared->bucket_count * sizeof(*shared->buckets)
            + capacity * (sizeof(LabBar) + sizeof(size_t));
        shared->last_used = ++use_clock;
        cache_bytes += shared->bytes;
        trim_to(cache_limit);
    } else {
        LabCachedMarket **item = &markets;
        while(*item != shared) item = &(*item)->next;
        *item = shared->next;
        if(--shared->users == 0) free_market(shared);
        shared = NULL;
    }
    pthread_cond_broadcast(&market_ready);
    pthread_mutex_unlock(&cache_lock);
    return shared;
}

const LabMarket *lab_cache_market(const LabCachedMarket *shared)
{
    return &shared->market;
}

static uint8_t executed_extrema(const LabBar *source, size_t first, size_t end, const LabBar *hour)
{
    bool seen_high = false, seen_low = false;
    uint8_t order = 0;
    for(size_t i = first; i < end; i++) {
        const LabBar *bar = &source[i];
        const double high = bar->tick_volume == 1 ? bar->close : bar->high;
        const double low = bar->tick_volume == 1 ? bar->close : bar->low;
        bool at_high = high == hour->high, at_low = low == hour->low;
        if(at_high && seen_low) order |= LAB_LOW_THEN_HIGH;
        if(at_low && seen_high) order |= LAB_HIGH_THEN_LOW;
        if(at_high && at_low) {
            bool low_first = lab_minute_low_first(source, bar);
            if(low_first || bar->open == low || bar->close == high) order |= LAB_LOW_THEN_HIGH;
            if(!low_first || bar->open == high || bar->close == low) order |= LAB_HIGH_THEN_LOW;
        }
        seen_high |= at_high;
        seen_low |= at_low;
        if(order == (LAB_HIGH_THEN_LOW | LAB_LOW_THEN_HIGH)) break;
    }
    return order;
}

static const uint8_t *reserve_extrema(LabCachedMarket *shared, bool *reserved)
{
    pthread_mutex_lock(&cache_lock);
    while(shared->preparing_extrema) pthread_cond_wait(&market_ready, &cache_lock);
    const size_t bytes = shared->market.count;
    if(shared->extrema_order || bytes > cache_limit) {
        const uint8_t *order = shared->extrema_order;
        pthread_mutex_unlock(&cache_lock);
        return order;
    }
    trim_to(cache_limit - bytes);
    if(cache_bytes > cache_limit - bytes) {
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    shared->preparing_extrema = true;
    *reserved = true;
    cache_bytes += bytes;
    shared->bytes += bytes;
    pthread_mutex_unlock(&cache_lock);
    return NULL;
}

static void finish_extrema(LabCachedMarket *shared, uint8_t *order, bool restored)
{
    pthread_mutex_lock(&cache_lock);
    shared->preparing_extrema = false;
    shared->extrema_order = order;
    shared->restored_extrema = restored && order;
    if(!order) {
        cache_bytes -= shared->market.count;
        shared->bytes -= shared->market.count;
    }
    pthread_cond_broadcast(&market_ready);
    pthread_mutex_unlock(&cache_lock);
}

const uint8_t *lab_cache_hour_extrema_order(LabCachedMarket *shared, const LabBar *source)
{
    bool reserved = false;
    const uint8_t *cached = reserve_extrema(shared, &reserved);
    if(!reserved) return cached;
    size_t bytes = shared->market.count;
    uint8_t *order = malloc(bytes);
    if(order) {
        for(size_t j = 0; j < bytes; j++) {
            size_t end = j + 1 < bytes ? shared->market.offsets[j+1] : shared->source_count;
            order[j] = executed_extrema(source, shared->market.offsets[j], end, &shared->market.bars[j]);
        }
    }
    finish_extrema(shared, order, false);
    return order;
}

static void release_market_at(LabCachedMarket *shared, uint64_t last_used)
{
#ifdef MVGP
    if(!last_used) {
        size_t users = atomic_load_explicit(&shared->users, memory_order_relaxed);
        if(users > 1 && atomic_compare_exchange_strong_explicit(&shared->users, &users, users - 1,
                                                               memory_order_release, memory_order_relaxed)) return;
    }
#endif
    pthread_mutex_lock(&cache_lock);
    if(--shared->users == 0 || last_used) shared->last_used = last_used ? last_used : ++use_clock;
    if(use_clock < last_used) use_clock = last_used;
    trim_to(cache_limit);
    pthread_mutex_unlock(&cache_lock);
}

void lab_cache_release(LabCachedMarket *shared)
{
    release_market_at(shared, 0);
}

static size_t signal_bucket(uint64_t hash, size_t count)
{
    return (hash ^ (hash >> 32) ^ (hash >> 16)) & (count - 1);
}

static void link_bucket(LabCachedMarket *shared, LabCachedSignal *signal)
{
    LabCachedSignal **bucket = &shared->buckets[signal_bucket(signal->hash, shared->bucket_count)];
    signal->bucket_next = *bucket;
    if(signal->bucket_next) signal->bucket_next->bucket_link = &signal->bucket_next;
    signal->bucket_link = bucket;
    *bucket = signal;
}

static void grow_signal_index(LabCachedMarket *shared, size_t signal_bytes)
{
    if(shared->signal_count / 2 < shared->bucket_count ||
        shared->bucket_count > SIZE_MAX / (2 * sizeof(*shared->buckets))) return;
    size_t growth = shared->bucket_count * sizeof(*shared->buckets);
    if(growth > cache_limit || signal_bytes > cache_limit - growth) return;
    size_t limit = cache_limit - growth - signal_bytes;
    LabCachedSignal **buckets = calloc(2 * shared->bucket_count, sizeof(*buckets));
    if(!buckets) return;
    trim_to(limit);
    if(cache_bytes > limit) {
        free(buckets);
        return;
    }
    free(shared->buckets);
    shared->buckets = buckets;
    shared->bucket_count *= 2;
    for(LabCachedSignal *signal = shared->signals; signal; signal = signal->next) link_bucket(shared, signal);
    shared->bytes += growth;
    cache_bytes += growth;
}

static LabCachedSignal *find_signal(LabCachedMarket *market, uint64_t hash, int period, SignalKind kind,
                                    const FormulaRequest *formula, bool wait)
{
    LabCachedSignal *head = market->buckets[signal_bucket(hash, market->bucket_count)];
    for(LabCachedSignal *item = head; item; item = item->bucket_next) {
        if(item->period == period && item->kind == kind &&
            (!formula || (item->hash == formula->hash && item->key_bytes == formula->key_bytes &&
                          memcmp(item->key, formula->key, item->key_bytes) == 0))) {
            if(item->preparing && !wait) return NULL;
            if(item->users++ == 0) {
                remove_idle(item);
                item->owner->active_signals++;
            }
            LabSeriesCacheStats *stats = series_stats(kind, formula && formula->full_formula);
            if(item->preparing && stats) stats->waits++;
            while(item->preparing) pthread_cond_wait(&market_ready, &cache_lock);
            item->last_used = ++use_clock;
            return item;
        }
    }
    return NULL;
}

static LabCachedSignal *find_covering_signal(const LabCachedMarket *window, uint64_t hash, int period,
                                            SignalKind kind, const FormulaRequest *formula)
{
    if(!window->borrowed_bars || !(kind == ATR_SMA || kind == CHANNEL_HIGH || kind == CHANNEL_LOW ||
                                   (formula && formula->finite_history))) return NULL;
    for(LabCachedMarket *outer = markets; outer; outer = outer->next) {
        if(outer == window || outer->preparing || !outer->borrowed_bars || outer->device != window->device ||
           outer->inode != window->inode || outer->offset > window->offset || outer->source_count < window->source_count)
            continue;
        size_t start = (window->offset - outer->offset) / sizeof(LabBar);
        if(start > outer->source_count - window->source_count) continue;
        LabCachedSignal *signal = find_signal(outer, hash, period, kind, formula, false);
        if(signal) return signal;
    }
    return NULL;
}

static void rolling_signals(const LabMarket *market, size_t period, SignalKind kind, void *series)
{
    size_t deque[1001], head = 0, length = 0;
    size_t *entries = series;
    unsigned char *exits = series;
    double *extrema = series;
    bool highest = kind == BREAKOUT_ENTRY || kind == CHANNEL_HIGH;
    for(size_t i = 0; i < market->count; i++) {
        double extreme = DBL_MAX;
        if(i >= 2) {
            size_t source = i - 2;
            if(length && source - deque[head] >= period) {
                head = (head + 1) % 1001;
                length--;
            }
            double value = highest ? market->bars[source].high : market->bars[source].low;
            while(length) {
                const LabBar *last = &market->bars[deque[(head + length - 1) % 1001]];
                if(highest ? value < last->high : value > last->low) break;
                length--;
            }
            deque[(head + length++) % 1001] = source;
            if(i >= period + 1) {
                const LabBar *bar = &market->bars[deque[head]];
                extreme = highest ? bar->high : bar->low;
            }
        }
        if(kind == BREAKOUT_ENTRY)
            entries[i] = i >= period + 1 && market->bars[i - 1].close > extreme ? i : market->count;
        else if(kind == BREAKOUT_EXIT)
            exits[i] = i >= period + 1 && market->bars[i - 1].close < extreme;
        else extrema[i] = extreme;
    }
    if(kind == BREAKOUT_ENTRY) {
        size_t next = market->count;
        for(size_t i = market->count; i > 0; i--) {
            if(entries[i - 1] < next) next = entries[i - 1];
            entries[i - 1] = next;
        }
    }
}

static size_t signal_stride(SignalKind kind)
{
    if(kind == BREAKOUT_ENTRY) return sizeof(size_t);
    if(kind == BREAKOUT_EXIT) return sizeof(unsigned char);
    if(kind == VOLATILITY) return 2 * sizeof(double);
    return sizeof(double);
}

static bool make_signal_room(size_t bytes)
{
    if(bytes > cache_limit) return false;
    trim_to(cache_limit - bytes);
    return cache_bytes <= cache_limit - bytes;
}

static LabCachedSignal *acquire_signal(LabCachedMarket *shared, int period, SignalKind kind,
                                       const FormulaRequest *formula, void **restored, LabSeriesMapping *mapping)
{
    const size_t stride = signal_stride(kind);
    size_t header = sizeof(LabCachedSignal) + (formula ? formula->key_bytes : 0);
    if(shared->market.count > (SIZE_MAX - header) / stride) return NULL;
    size_t bytes = header + shared->market.count * stride;
    pthread_mutex_lock(&cache_lock);
    uint64_t hash = formula ? formula->hash : (uint64_t)period * 17 + (uint64_t)kind;
    LabCachedSignal *signal = find_signal(shared, hash, period, kind, formula, true);
    LabSeriesCacheStats *stats = series_stats(kind, formula && formula->full_formula);
    if(!signal && !restored) {
        signal = find_covering_signal(shared, hash, period, kind, formula);
        if(signal) stats->slice_hits++;
    }
    if(signal) {
        if(stats && !restored) stats->hits++;
        signal->reused = true;
        if(formula) {
            if(formula->full_formula && !signal->full_formula) {
                gp_stats.subexpression.bytes -= signal->bytes;
                gp_stats.formula.bytes += signal->bytes;
                signal->full_formula = true;
            }
        }
        goto unlock;
    }
    bool require_repeat = true;
#ifdef MGEN4_CPU
    require_repeat = (shared->period == 60 && formula && formula->cheap_on_first_use) ||
        cache_limit <= cache_bytes || bytes > cache_limit - cache_bytes ||
        cache_limit - cache_bytes < cache_limit / 32;
#endif
    if(formula && !restored && require_repeat) {
        size_t slot = formula->hash % (sizeof(shared->seen_formulas) / sizeof(*shared->seen_formulas));
        if(shared->seen_formulas[slot] != formula->hash) {
            shared->seen_formulas[slot] = formula->hash;
            goto unlock;
        }
    }
    if(mapping && shared->mapping && mapping != shared->mapping) {
        errno = EBUSY;
        goto unlock;
    }
    if(kind == VOLATILITY || stats || restored) {
        if(!make_signal_room(bytes)) {
            if(restored) errno = ENOSPC;
            goto unlock;
        }
    }
    signal = calloc(1, header);
    if(!signal) goto unlock;
    signal->series = restored ? *restored : malloc(shared->market.count * stride);
    if(!signal->series) {
        free(signal);
        signal = NULL;
        goto unlock;
    }
    if(restored) *restored = NULL;
    if(restored) {
        signal->restored=true;
        shared->restored_signals++;
    }
    if(mapping) {
        signal->mapped = true;
        shared->mapping = mapping;
        shared->mapped_signals++;
        __atomic_add_fetch(&mapping->refs, 1, __ATOMIC_RELAXED);
    }
    signal->kind = kind;
    signal->hash = hash;
    if(formula) {
        signal->full_formula = formula->full_formula;
        signal->key_bytes = formula->key_bytes;
        memcpy(signal->key, formula->key, formula->key_bytes);
    }
    signal->period = period;
    signal->users = 1;
    signal->preparing = true;
    signal->bytes = bytes;
    signal->owner = shared;
    grow_signal_index(shared, bytes);
    shared->active_signals++;
    signal->next = shared->signals;
    if(signal->next) signal->next->market_link = &signal->next;
    signal->market_link = &shared->signals;
    shared->signals = signal;
    link_bucket(shared, signal);
    shared->signal_count++;
    cache_bytes += bytes;
    if(stats) stats->bytes += bytes;
    trim_to(cache_limit);
    pthread_mutex_unlock(&cache_lock);

    if(!restored) {
        if(kind == VOLATILITY) lab_plan_build_volatility(&shared->market, period, signal->series);
        else if(kind == ATR_SMA) lab_plan_build_atr_sma(&shared->market, period, signal->series);
        else if(formula) formula->build(&shared->market, formula->context, signal->series);
        else rolling_signals(&shared->market, (size_t)period, kind, signal->series);
    }
    pthread_mutex_lock(&cache_lock);
    signal->preparing = false;
    if(restored) {
        signal->reused = true;
        if(stats) stats->restored++;
    } else if(stats) stats->builds++;
    signal->last_used = ++use_clock;
    pthread_cond_broadcast(&market_ready);
unlock:
    pthread_mutex_unlock(&cache_lock);
    return signal;
}

LabCachedSignal *lab_cache_indicator(LabCachedMarket *shared, int period, bool entry)
{
    if(period < 1 || period > 1000) return NULL;
    return acquire_signal(shared, period, entry ? BREAKOUT_ENTRY : BREAKOUT_EXIT, NULL, NULL, NULL);
}

LabCachedSignal *lab_cache_volatility(LabCachedMarket *shared, int period)
{
    if(period < 1) return NULL;
    return acquire_signal(shared, period, VOLATILITY, NULL, NULL, NULL);
}

LabCachedSignal *lab_cache_atr_sma(LabCachedMarket *shared, int period)
{
    if(period < 1 || period > 1000) return NULL;
    return acquire_signal(shared, period, ATR_SMA, NULL, NULL, NULL);
}

LabCachedSignal *lab_cache_channel(LabCachedMarket *shared, int period, bool highest)
{
    if(period < 1 || period > 1000) return NULL;
    return acquire_signal(shared, period, highest ? CHANNEL_HIGH : CHANNEL_LOW, NULL, NULL, NULL);
}

static uint64_t formula_hash(const void *key, size_t key_bytes)
{
    const unsigned char *data = key;
    uint64_t hash = UINT64_C(14695981039346656037);
    for(size_t i = 0; i < key_bytes; i++) hash = (hash ^ data[i]) * UINT64_C(1099511628211);
    return hash;
}

LabCachedSignal *lab_cache_formula(LabCachedMarket *shared, const void *key, size_t key_bytes, bool full_formula,
    bool cheap_on_first_use, bool finite_history,
    void (*build)(const LabMarket *, void *, double *), void *context)
{
    if(key_bytes > SIZE_MAX - sizeof(LabCachedSignal)) return NULL;
    FormulaRequest formula = {key, key_bytes, formula_hash(key, key_bytes), full_formula, build, context,
                              cheap_on_first_use, finite_history};
    return acquire_signal(shared, 0, FORMULA, &formula, NULL, NULL);
}

static size_t configured_cache_limit(size_t bytes)
{
#ifdef MVGP
    if(host_indicator_limit && host_indicator_limit < bytes) return host_indicator_limit;
#endif
    return bytes;
}

#ifdef MVGP
void lab_cache_set_host_indicator_limit(size_t max_bytes)
{
    pthread_mutex_lock(&cache_lock);
    const bool reduced = max_bytes && (!host_indicator_limit || max_bytes < host_indicator_limit);
    host_indicator_limit = max_bytes;
    configured_limit = configured_cache_limit(configured_limit);
    const size_t before = cache_bytes;
    if(cache_limit > configured_limit) {
        cache_limit = configured_limit;
        trim_to(cache_limit);
    }
    const bool trimmed = cache_bytes < before;
    if(reduced) host_reclaim_pending = cache_bytes > max_bytes;
    else if(!max_bytes) host_reclaim_pending = false;
    pthread_mutex_unlock(&cache_lock);
    if(trimmed) malloc_trim(0);
}

void lab_cache_set_host_snapshot_limit(size_t max_bytes)
{
    pthread_mutex_lock(&cache_lock);
    host_snapshot_limit = max_bytes;
    pthread_mutex_unlock(&cache_lock);
}
#endif

void lab_cache_set_limit(size_t bytes)
{
    pthread_mutex_lock(&cache_lock);
    configured_limit = cache_limit = configured_cache_limit(bytes);
    trim_to(cache_limit);
    pthread_mutex_unlock(&cache_lock);
}

void lab_cache_set_pressure_limit(size_t bytes)
{
    pthread_mutex_lock(&cache_lock);
    cache_limit = bytes < configured_limit ? bytes : configured_limit;
    trim_inactive_under_pressure(cache_limit);
    pthread_mutex_unlock(&cache_lock);
}

#if defined(MGEN4_CPU) || defined(MVGP)
static struct {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    LabMemoryPressure group;
    bool started, stopping, final;
#ifdef MVGP
    uint64_t headroom;
#endif
} cpu_budget = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER};

static void constrain_memory(uint64_t capacity, uint64_t available, uint64_t *total, uint64_t *room, uint64_t *release)
{
    if(capacity < *total) *total = capacity;
    const uint64_t reserve = capacity / 16;
    const uint64_t spare = available > reserve ? available - reserve : 0;
    if(spare < *room) *room = spare;
    if(available < reserve && reserve - available > *release) *release = reserve - available;
}

static bool update_cpu_budget(void)
{
    LabMemoryPressure memory = cpu_budget.group;
    lab_read_host_memory(&memory);
    if(!memory.host_total) return false;
    uint64_t total = memory.host_total, room = UINT64_MAX, release = 0;
    constrain_memory(total, memory.host_available, &total, &room, &release);
    const char *root = memory.unified ? "/sys/fs/cgroup" : "/sys/fs/cgroup/memory";
    const size_t root_length = strlen(root);
    while(strlen(memory.directory) >= root_length) {
        if(lab_read_group_memory(&memory)) {
            const uint64_t available = memory.working < memory.limit ? memory.limit - memory.working : 0;
            constrain_memory(memory.limit, available, &total, &room, &release);
        }
        if(strlen(memory.directory) == root_length) break;
        char *parent = strrchr(memory.directory, '/');
        if(!parent || parent < memory.directory + root_length) break;
        *parent = 0;
    }
    const uint64_t after_reserve = total - total / 16;
    const uint64_t validation = after_reserve / 16;
    const uint64_t hard = cpu_budget.final ? validation : after_reserve - validation;
    pthread_mutex_lock(&cache_lock);
#ifdef MVGP
    cpu_budget.headroom = room;
#endif
    configured_limit = configured_cache_limit(hard > SIZE_MAX ? SIZE_MAX : (size_t)hard);
    uint64_t capacity;
    if(release) capacity = release >= cache_bytes ? 0 : cache_bytes - release;
    else {
        const uint64_t share = cpu_budget.final ? room / 16 : room - room / 16;
        capacity = share > UINT64_MAX - cache_bytes ? UINT64_MAX : cache_bytes + share;
    }
    cache_limit = capacity < configured_limit ? (size_t)capacity : configured_limit;
    const size_t before = cache_bytes;
    trim_to(cache_limit);
    bool reclaim = release && cache_bytes < before;
#ifdef MVGP
    if(host_reclaim_pending && cache_bytes <= host_indicator_limit) {
        host_reclaim_pending = false;
        reclaim = true;
    }
#endif
    pthread_mutex_unlock(&cache_lock);
    if(reclaim) malloc_trim(0);
    return true;
}

#ifdef MVGP
uint64_t lab_cache_resource_headroom(void)
{
    pthread_mutex_lock(&cache_lock);
    const uint64_t room = cpu_budget.headroom;
    pthread_mutex_unlock(&cache_lock);
    return room;
}
#endif

static void *monitor_cpu_budget(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&cpu_budget.lock);
    while(!cpu_budget.stopping) {
        struct timespec wake;
        clock_gettime(CLOCK_REALTIME, &wake);
        ++wake.tv_sec;
        pthread_cond_timedwait(&cpu_budget.wake, &cpu_budget.lock, &wake);
        if(!cpu_budget.stopping) update_cpu_budget();
    }
    pthread_mutex_unlock(&cpu_budget.lock);
    return NULL;
}

bool lab_cache_start_cpu_budget(bool final_executor)
{
    lab_locate_memory_group(&cpu_budget.group, true);
    cpu_budget.final = final_executor;
    if(!update_cpu_budget()) return false;
#ifdef MVGP
    const char *name = "mvGP";
#else
    const char *name = "mGen4";
#endif
    fprintf(stderr, "%s %s RAM cache limit %zu bytes, available budget %zu bytes\n", name,
            final_executor ? "final" : "search", configured_limit, cache_limit);
    sigset_t signals, original;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if(pthread_sigmask(SIG_BLOCK, &signals, &original)) return false;
    cpu_budget.stopping = false;
    cpu_budget.started = pthread_create(&cpu_budget.thread, NULL, monitor_cpu_budget, NULL) == 0;
    pthread_sigmask(SIG_SETMASK, &original, NULL);
    return cpu_budget.started;
}

static void stop_cpu_budget(void)
{
    if(!cpu_budget.started) return;
    pthread_mutex_lock(&cpu_budget.lock);
    cpu_budget.stopping = true;
    pthread_cond_signal(&cpu_budget.wake);
    pthread_mutex_unlock(&cpu_budget.lock);
    pthread_join(cpu_budget.thread, NULL);
    cpu_budget.started = false;
}
#endif

LabGpCacheStats lab_cache_gp_stats(void)
{
    pthread_mutex_lock(&cache_lock);
    LabGpCacheStats stats = gp_stats;
    stats.used_bytes = cache_bytes;
    stats.budget_bytes = configured_limit;
    stats.effective_budget_bytes = cache_limit;
    pthread_mutex_unlock(&cache_lock);
    return stats;
}

const double *lab_cache_values(const LabCachedSignal *signal)
{
    return signal->series;
}

const double *lab_cache_window_values(const LabCachedSignal *signal, const LabCachedMarket *window)
{
    size_t start = (window->offset - signal->owner->offset) / sizeof(LabBar);
    return (const double *)signal->series + start;
}

const size_t *lab_cache_entries(const LabCachedSignal *signal)
{
    return signal->series;
}

const unsigned char *lab_cache_exits(const LabCachedSignal *signal)
{
    return signal->series;
}

static void release_indicator_at(LabCachedSignal *signal, uint64_t last_used)
{
    if(!signal) return;
    pthread_mutex_lock(&cache_lock);
    if(--signal->users == 0) {
        signal->owner->active_signals--;
        signal->last_used = last_used ? last_used : ++use_clock;
        if(use_clock < last_used) use_clock = last_used;
        append_idle(signal);
    }
    trim_to(cache_limit);
    pthread_mutex_unlock(&cache_lock);
}

void lab_cache_release_indicator(LabCachedSignal *signal)
{
    release_indicator_at(signal, 0);
}

enum { GP_SERIES_ALIGNMENT = 8, CPU_SERIES_ALIGNMENT = 4096 };

typedef struct {
    uint64_t offset, source_count, rows;
    uint32_t kind, period, key_bytes, flags;
} SeriesRecord;

typedef struct {
    uint64_t offset, source_count, rows, last_used;
} MarketRecord;

_Static_assert(sizeof(SeriesRecord) == 40 && sizeof(MarketRecord) == 32 && sizeof(double) == 8,
               "Invalid series snapshot ABI");

static bool matches_snapshot(const LabCachedMarket *market, dev_t device, ino_t inode)
{
    return market->period == hourly.period && market->device == device && market->inode == inode;
}

static bool emit_values(const void *data, size_t bytes, uint64_t source_offset, LabSeriesWrite write,
                        LabSeriesValues values, void *context, uint64_t *offset)
{
    static const uint8_t zeros[CPU_SERIES_ALIGNMENT] = {0};
    size_t alignment = values ? CPU_SERIES_ALIGNMENT : GP_SERIES_ALIGNMENT;
    size_t padding = (alignment - *offset % alignment) % alignment;
    if(!write(zeros, padding, context)) return false;
    bool ok = values ? values(data, bytes, source_offset, context) : write(data, bytes, context);
    if(ok) *offset += padding + bytes;
    return ok;
}

static bool emit_series(const LabCachedSignal *s, uint64_t stamp, LabSeriesWrite write, LabSeriesValues values,
                        void *context, uint64_t *offset, GpSeriesSnapshot *snapshot)
{
    const LabCachedMarket *m = s->owner;
    if(s->key_bytes > UINT32_MAX) { errno = EOVERFLOW; return false; }
    const size_t stride = signal_stride(s->kind), bytes = m->market.count * stride;
    const SeriesRecord record = {m->offset, m->source_count, m->market.count, s->kind, (uint32_t)s->period,
        (uint32_t)s->key_bytes, (uint32_t)s->full_formula | ((uint32_t)(values || s->reused) << 1) | ((uint32_t)stride << 2)};
    if(!write(&record, sizeof(record), context) || !write(&stamp, sizeof(stamp), context) ||
       !write(s->key, s->key_bytes, context)) return false;
    *offset += sizeof(record) + sizeof(stamp) + s->key_bytes;
    const uint64_t source_offset = s->mapped ? (uint64_t)((const char *)s->series - (const char *)m->mapping->base) : UINT64_MAX;
    if(!emit_values(s->series, bytes, source_offset, write, values, context, offset)) return false;
    snapshot->entries++;
    snapshot->bytes += bytes;
    return true;
}

static bool emit_market(const LabCachedMarket *m, uint64_t stamp, LabSeriesWrite write, LabSeriesValues values,
                        void *context, uint64_t *offset, GpSeriesSnapshot *snapshot)
{
    static const uint64_t empty_filter[sizeof(m->seen_formulas) / sizeof(uint64_t)] = {0};
    const MarketRecord record = {m->offset, m->source_count, m->market.count, stamp};
    const uint8_t has_extrema = m->extrema_order != NULL;
    if(!write(&record, sizeof(record), context) ||
       !write(values ? empty_filter : m->seen_formulas, sizeof(m->seen_formulas), context) ||
       !write(&has_extrema, sizeof(has_extrema), context)) return false;
    *offset += sizeof(record) + sizeof(m->seen_formulas) + sizeof(has_extrema);
    if(has_extrema) {
        if(values) {
            uint64_t previous = m->restored_extrema ? m->extrema_source_offset : UINT64_MAX;
            if(!emit_values(m->extrema_order, m->market.count, previous, write, values, context, offset)) return false;
        } else {
            if(!write(m->extrema_order, m->market.count, context)) return false;
            *offset += m->market.count;
        }
        snapshot->entries++;
        snapshot->bytes += m->market.count;
    }
    return true;
}

#ifdef MGEN4_CPU
static int compare_series(const void *left, const void *right)
{
    const LabCachedSignal *a = *(const LabCachedSignal *const *)left, *b = *(const LabCachedSignal *const *)right;
    if(a->owner->offset != b->owner->offset) return a->owner->offset < b->owner->offset ? -1 : 1;
    if(a->owner->source_count != b->owner->source_count) return a->owner->source_count < b->owner->source_count ? -1 : 1;
    if(a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
    if(a->period != b->period) return a->period < b->period ? -1 : 1;
    if(a->key_bytes != b->key_bytes) return a->key_bytes < b->key_bytes ? -1 : 1;
    return memcmp(a->key, b->key, a->key_bytes);
}

static int compare_markets(const void *left, const void *right)
{
    const LabCachedMarket *a = *(const LabCachedMarket *const *)left, *b = *(const LabCachedMarket *const *)right;
    if(a->offset != b->offset) return a->offset < b->offset ? -1 : 1;
    if(a->source_count != b->source_count) return a->source_count < b->source_count ? -1 : 1;
    return 0;
}

static GpSeriesSnapshot write_cpu_series(LabSeriesWrite write, LabSeriesValues values, void *context, uint64_t offset, dev_t device, ino_t inode)
{
    GpSeriesSnapshot snapshot = {0};
    uint64_t counts[2] = {0};
    bool computed = false;
    for(const LabCachedMarket *m = markets; m; m = m->next) {
        if(!matches_snapshot(m, device, inode)) continue;
        if(m->preparing || m->preparing_extrema || m->active_signals) return (GpSeriesSnapshot){.error=EBUSY};
        counts[0] += m->signal_count;
        counts[1] += m->extrema_order != NULL;
        computed |= m->signal_count > m->restored_signals || (m->extrema_order && !m->restored_extrema);
    }
    if(!computed) return snapshot;
    const LabCachedSignal **items = counts[0] ? calloc(counts[0], sizeof(*items)) : NULL;
    const LabCachedMarket **ranges = counts[1] ? calloc(counts[1], sizeof(*ranges)) : NULL;
    if((counts[0] && !items) || (counts[1] && !ranges)) { snapshot.error = ENOMEM; goto done; }
    size_t series = 0, range = 0;
    for(const LabCachedMarket *m = markets; m; m = m->next) {
        if(!matches_snapshot(m, device, inode)) continue;
        if(m->extrema_order) ranges[range++] = m;
        for(const LabCachedSignal *s = m->signals; s; s = s->next) items[series++] = s;
    }
    if(series > 1) qsort(items, series, sizeof(*items), compare_series);
    if(range > 1) qsort(ranges, range, sizeof(*ranges), compare_markets);
    offset += sizeof(counts);
    if(!write(counts, sizeof(counts), context)) snapshot.error = errno ? errno : EIO;
    for(size_t i = 0; i < series && !snapshot.error; i++)
        if(!emit_series(items[i], i + 1, write, values, context, &offset, &snapshot)) snapshot.error = errno ? errno : EIO;
    for(size_t i = 0; i < range && !snapshot.error; i++)
        if(!emit_market(ranges[i], i + 1, write, values, context, &offset, &snapshot)) snapshot.error = errno ? errno : EIO;
done:
    free(ranges);
    free(items);
    return snapshot;
}

GpSeriesSnapshot lab_cache_write_cpu_series(LabSeriesWrite write, LabSeriesValues values, void *context,
                                           uint64_t offset, dev_t device, ino_t inode)
{
    stop_cpu_budget();
    pthread_mutex_lock(&cache_lock);
    GpSeriesSnapshot snapshot = write_cpu_series(write, values, context, offset, device, inode);
    pthread_mutex_unlock(&cache_lock);
    return snapshot;
}
#endif

#ifdef MVGP
static uint64_t select_recent_gp_series(uint64_t available, dev_t device, ino_t inode,
                                       const LabCachedSignal **oldest_cold, const LabCachedSignal **oldest_hot)
{
    const LabCachedSignal *cold = cold_signals.newest, *hot = idle_signals.newest;
    uint64_t count = 0;
    *oldest_cold = *oldest_hot = NULL;
    while(cold || hot) {
        const bool take_cold = cold && (!hot || cold->last_used >= hot->last_used);
        const LabCachedSignal *signal = take_cold ? cold : hot;
        if(take_cold) cold = signal->idle_older;
        else hot = signal->idle_older;
        if(!matches_snapshot(signal->owner, device, inode)) continue;
        const uint64_t overhead = sizeof(SeriesRecord) + sizeof(signal->last_used) + GP_SERIES_ALIGNMENT - 1u;
        const uint64_t values = signal->owner->market.count * signal_stride(signal->kind);
        if(overhead > available || signal->key_bytes > available - overhead ||
           values > available - overhead - signal->key_bytes) break;
        available -= overhead + signal->key_bytes + values;
        if(take_cold) *oldest_cold = signal;
        else *oldest_hot = signal;
        count++;
    }
    return count;
}
#endif

GpSeriesSnapshot lab_cache_write_gp_series(LabSeriesWrite write, void *context, uint64_t offset, dev_t device, ino_t inode)
{
    GpSeriesSnapshot snapshot = {0};
    uint64_t counts[2] = {0};
    pthread_mutex_lock(&cache_lock);
#ifdef MVGP
    uint64_t available = 0;
    if(host_snapshot_limit) {
        if(offset > host_snapshot_limit || sizeof(counts) > host_snapshot_limit - offset) {
            snapshot.error = EFBIG;
            goto done;
        }
        available = host_snapshot_limit - offset - sizeof(counts);
    }
#endif
    for(LabCachedMarket *m = markets; m; m = m->next) {
        if(!matches_snapshot(m, device, inode)) continue;
        counts[1]++;
        if(m->preparing || m->preparing_extrema || m->active_signals) {
            snapshot.error = EBUSY;
            goto done;
        }
        counts[0] += m->signal_count;
#ifdef MVGP
        if(host_snapshot_limit) {
            const uint64_t metadata = sizeof(MarketRecord) + sizeof(m->seen_formulas) + sizeof(uint8_t);
            const uint64_t extrema = m->extrema_order ? m->market.count : 0;
            if(metadata > available || extrema > available - metadata) {
                snapshot.error = EFBIG;
                goto done;
            }
            available -= metadata + extrema;
        }
#endif
    }
    const LabCachedSignal *cold = cold_signals.oldest, *hot = idle_signals.oldest;
#ifdef MVGP
    if(host_snapshot_limit) counts[0] = select_recent_gp_series(available, device, inode, &cold, &hot);
#endif
    if(!write(counts, sizeof(counts), context)) goto io_error;
    offset += sizeof(counts);
    while(cold || hot) {
        const LabCachedSignal *s;
        if(cold && (!hot || cold->last_used < hot->last_used)) {
            s = cold;
            cold = cold->idle_newer;
        } else {
            s = hot;
            hot = hot->idle_newer;
        }
        const LabCachedMarket *m = s->owner;
        if(!matches_snapshot(m, device, inode)) continue;
        if(!emit_series(s, s->last_used, write, NULL, context, &offset, &snapshot)) goto io_error;
    }
    if(snapshot.entries != counts[0]) { snapshot.error = EBUSY; goto done; }
    for(const LabCachedMarket *m = markets; m; m = m->next) {
        if(!matches_snapshot(m, device, inode)) continue;
        if(!emit_market(m, m->last_used, write, NULL, context, &offset, &snapshot)) goto io_error;
    }
    goto done;
io_error:
    snapshot.error = errno ? errno : EIO;
done:
    pthread_mutex_unlock(&cache_lock);
    return snapshot;
}

static bool read_part(LabSeriesReader *reader, void *target, size_t bytes)
{
    if(bytes > reader->remaining) { errno = EBADMSG; return false; }
    if(bytes && !reader->read(reader->context, target, bytes)) return false;
    reader->remaining -= bytes;
    reader->offset += bytes;
    return true;
}

static int discard_series_bytes(LabSeriesReader *reader, size_t bytes)
{
    uint8_t discard[8192];
    while(bytes) {
        size_t size = bytes < sizeof(discard) ? bytes : sizeof(discard);
        if(!read_part(reader, discard, size)) return errno;
        bytes -= size;
    }
    return 0;
}

static int read_padding(LabSeriesReader *reader, size_t alignment)
{
    static const uint8_t zeros[CPU_SERIES_ALIGNMENT] = {0};
    uint8_t padding[CPU_SERIES_ALIGNMENT];
    size_t bytes = (alignment - reader->offset % alignment) % alignment;
    if(!read_part(reader, padding, bytes)) return errno;
    return memcmp(padding, zeros, bytes) == 0 ? 0 : EBADMSG;
}

static LabCachedMarket *restore_market(const LabBar *bars, size_t count, dev_t device, ino_t inode,
                                       uint64_t offset, uint64_t source_count, uint64_t rows)
{
    uint64_t start = offset / sizeof(*bars);
    if(offset % sizeof(*bars) || start >= count || source_count > count - start || !rows || rows > source_count) {
        errno = EBADMSG;
        return NULL;
    }
    LabCachedMarket *market = lab_cache_acquire(bars + start, source_count, hourly.period, device, inode, offset);
    if(!market) { errno = ENOMEM; return NULL; }
    if(market->market.count == rows) return market;
    lab_cache_release(market);
    errno = EBADMSG;
    return NULL;
}

static int read_extrema(LabSeriesReader *reader, unsigned int version, LabCachedMarket *market, GpSeriesSnapshot *snapshot)
{
    uint8_t present;
    if(!read_part(reader, &present, sizeof(present))) return errno;
    if(!present) return 0;
    if(version >= 4) {
        int error = read_padding(reader, CPU_SERIES_ALIGNMENT);
        if(error) return error;
    }
    const uint64_t previous_offset = reader->offset;
    const size_t bytes = market->market.count;
    if(present != 1 || bytes > reader->remaining) return EBADMSG;
    bool reserved = false;
    if(reserve_extrema(market, &reserved)) return EBADMSG;
    if(reserved) {
        uint8_t *order = malloc(bytes);
        int error = 0;
        if(!order) error = ENOMEM;
        else if(!read_part(reader, order, bytes)) error = errno;
        if(error) {
            free(order);
            order = NULL;
        }
        market->extrema_source_offset = previous_offset;
        finish_extrema(market, order, true);
        if(error) return error;
    } else {
        int error = discard_series_bytes(reader, bytes);
        if(error) return error;
    }
    snapshot->read_entries++;
    snapshot->read_bytes += bytes;
    return 0;
}

static int read_series(LabSeriesReader *reader, unsigned int version, const LabBar *bars, size_t count,
                       dev_t device, ino_t inode, GpSeriesSnapshot *snapshot)
{
    SeriesRecord record;
    const bool legacy = version == 1;
    uint64_t last_used = 0;
    if(!read_part(reader, &record, sizeof(record)) ||
       (!legacy && !read_part(reader, &last_used, sizeof(last_used)))) return errno;
    const bool formula = record.kind == FORMULA, full = (record.flags & 1) != 0;
    if(record.kind > FORMULA || (version < 3 && record.kind < ATR_SMA)) return EBADMSG;
    const size_t stride = signal_stride((SignalKind)record.kind);
    const uint32_t max_period = record.kind == VOLATILITY ? INT_MAX : 1000;
    if((version >= 3 ? record.flags >> 2 != stride : record.flags > (legacy ? 1u : 3u)) ||
       (!legacy && (!last_used || last_used == UINT64_MAX)) ||
       (formula ? (record.period != 0 || !record.key_bytes) :
        (record.period == 0 || record.period > max_period || record.key_bytes || full)) ||
       record.key_bytes > lab_plan_max_formula_key_bytes() || record.key_bytes > reader->remaining ||
       record.rows > (reader->remaining - record.key_bytes) / stride ||
       record.rows > SIZE_MAX / stride) return EBADMSG;
    LabCachedMarket *m = restore_market(bars, count, device, inode, record.offset, record.source_count, record.rows);
    if(!m) return errno;
    const size_t bytes = (size_t)record.rows * stride;
    void *key = record.key_bytes ? malloc(record.key_bytes) : NULL;
    void *values = NULL;
    LabSeriesMapping *mapping = version >= 3 && reader->borrow ? reader->mapping : NULL;
    bool retain = true;
    int error = 0;
    if(record.key_bytes && !key) error = ENOMEM;
    else if(!read_part(reader, key, record.key_bytes)) error = errno;
    if(!error && version >= 3) error = read_padding(reader, version >= 4 ? CPU_SERIES_ALIGNMENT : GP_SERIES_ALIGNMENT);
    if(!error) {
        if(bytes > reader->remaining) error = EBADMSG;
        else if(mapping) {
            if(reader->borrow(reader->context, bytes, &values)) {
                reader->remaining -= bytes;
                reader->offset += bytes;
            } else error = errno;
        } else {
            const size_t overhead = sizeof(LabCachedSignal) + record.key_bytes;
            if(bytes > SIZE_MAX - overhead) error = EBADMSG;
            else {
                size_t needed = overhead + bytes;
                pthread_mutex_lock(&cache_lock);
                retain = make_signal_room(needed);
                if(retain) cache_bytes += needed;
                pthread_mutex_unlock(&cache_lock);
                if(retain) {
                    values = malloc(bytes);
                    if(!values) error = ENOMEM;
                    else if(!read_part(reader, values, bytes)) error = errno;
                    pthread_mutex_lock(&cache_lock);
                    cache_bytes -= needed;
                    pthread_mutex_unlock(&cache_lock);
                } else error = discard_series_bytes(reader, bytes);
            }
        }
    }
    if(!error && retain) {
        FormulaRequest request = {.key = key, .key_bytes = record.key_bytes, .full_formula = full};
        if(formula) request.hash = formula_hash(key, record.key_bytes);
        errno = ENOMEM;
        LabCachedSignal *s = acquire_signal(m, (int)record.period, (SignalKind)record.kind,
                                            formula ? &request : NULL, &values, mapping);
        if(s) {
            if(values) error = EBADMSG;
            s->reused = legacy || (record.flags & 2);
            release_indicator_at(s, last_used);
        } else if(errno != ENOSPC) error = errno;
    }
    if(!mapping) free(values);
    free(key);
    lab_cache_release(m);
    if(!error) {
        snapshot->read_entries++;
        snapshot->read_bytes += bytes;
    }
    return error;
}

static void discard_restored_series(dev_t device, ino_t inode)
{
    pthread_mutex_lock(&cache_lock);
    for(LabCachedMarket **link = &markets; *link;) {
        LabCachedMarket *m = *link;
        if(matches_snapshot(m, device, inode)) {
            if(!m->users) {
                *link = m->next;
                cache_bytes -= m->bytes;
                free_market(m);
                continue;
            }
            while(m->signals) free_signal(m->signals);
            memset(m->seen_formulas, 0, sizeof(m->seen_formulas));
            if(m->extrema_order) {
                free(m->extrema_order);
                m->extrema_order = NULL;
                m->bytes -= m->market.count;
                cache_bytes -= m->market.count;
            }
        }
        link = &m->next;
    }
    gp_stats = (LabGpCacheStats){0};
    pthread_mutex_unlock(&cache_lock);
}

GpSeriesSnapshot lab_cache_read_gp_series(LabSeriesReader *reader, unsigned int version, const LabBar *bars,
                                          size_t count, dev_t device, ino_t inode)
{
    GpSeriesSnapshot snapshot = {0};
    const bool legacy = version == 1;
    uint64_t counts[2] = {0};
    if(!legacy && !read_part(reader, counts, sizeof(counts))) snapshot.error = errno;
    while(!snapshot.error && (legacy ? reader->remaining != 0 : snapshot.read_entries < counts[0])) {
        snapshot.error = read_series(reader, version, bars, count, device, inode, &snapshot);
    }
    for(uint64_t i = 0; !snapshot.error && i < counts[1]; i++) {
        MarketRecord record;
        if(!read_part(reader, &record, sizeof(record))) { snapshot.error = errno; break; }
        if(!record.last_used || record.last_used == UINT64_MAX) { snapshot.error = EBADMSG; break; }
        LabCachedMarket *m = restore_market(bars, count, device, inode, record.offset, record.source_count, record.rows);
        if(!m) { snapshot.error = errno; break; }
        if(!read_part(reader, m->seen_formulas, sizeof(m->seen_formulas))) snapshot.error = errno;
        else if(version >= 3) snapshot.error = read_extrema(reader, version, m, &snapshot);
        release_market_at(m, record.last_used);
    }
    if(reader->remaining && !snapshot.error) snapshot.error = EBADMSG;
    if(!snapshot.error) snapshot.error = reader->verify(reader->context);
    if(!snapshot.error) {
        pthread_mutex_lock(&cache_lock);
        for(LabCachedMarket *m = markets; m; m = m->next) {
            if(!matches_snapshot(m, device, inode)) continue;
            if(m->extrema_order) {
                snapshot.entries++;
                snapshot.bytes += m->market.count;
            }
            for(LabCachedSignal *s = m->signals; s; s = s->next) {
                snapshot.entries++;
                snapshot.bytes += m->market.count * signal_stride(s->kind);
            }
        }
        pthread_mutex_unlock(&cache_lock);
    }
    if(snapshot.error) {
        discard_restored_series(device, inode);
        snapshot.entries = snapshot.bytes = snapshot.read_entries = snapshot.read_bytes = 0;
    }
    return snapshot;
}

void lab_cache_clear(void)
{
#if defined(MGEN4_CPU) || defined(MVGP)
    stop_cpu_budget();
#endif
    pthread_mutex_lock(&cache_lock);
    while(markets) {
        LabCachedMarket *item = markets;
        markets = item->next;
        cache_bytes -= item->bytes;
        free_market(item);
    }
    if(hourly.period != 60) free(hourly.market.bars);
    else cache_bytes -= hourly.market.count * sizeof(size_t);
    free(hourly.market.offsets);
    hourly.market = (LabMarket){0};
    hourly.period = 0;
    gp_stats = (LabGpCacheStats){0};
    pthread_mutex_unlock(&cache_lock);
}
