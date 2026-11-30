#define _POSIX_C_SOURCE 200809L
#include "mgen2-discovery.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { HOUR_SECONDS = 3600 };

typedef struct {
    time_t second;
    uint64_t scores;
} ScoreCount;

struct GpDiscovery {
    pthread_mutex_t score_lock;
    uint64_t evaluated;
    ScoreCount counts[HOUR_SECONDS];
    json_object *qualified, *annual;
    time_t started;
};

static time_t current_second(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

GpDiscovery *gp_discovery_open(uint64_t evaluated)
{
    GpDiscovery *store = calloc(1, sizeof(*store));
    if(!store) return NULL;
    if(pthread_mutex_init(&store->score_lock, NULL)) { free(store); return NULL; }
    store->evaluated = evaluated;
    store->qualified = json_object_new_object();
    store->annual = json_object_new_object();
    if(!store->qualified || !store->annual) {
        gp_discovery_close(store);
        return NULL;
    }
    store->started = current_second();
    return store;
}

void gp_discovery_close(GpDiscovery *store)
{
    if(!store) return;
    pthread_mutex_destroy(&store->score_lock);
    json_object_put(store->qualified);
    json_object_put(store->annual);
    free(store);
}

bool gp_ledger_key(json_object *report, char key[65])
{
    json_object *history, *holdout, *ledger;
    if(!json_object_object_get_ex(report, "trades", &history) ||
       !json_object_object_get_ex(report, "holdout", &holdout) ||
       !json_object_object_get_ex(holdout, "trades_ledger", &ledger)) return false;
    const char *full = json_object_to_json_string_ext(history, JSON_C_TO_STRING_PLAIN);
    const char *tail = json_object_to_json_string_ext(ledger, JSON_C_TO_STRING_PLAIN);
    if(!full || !tail) return false;
    char pair[129];
    gp_sha256(full, strlen(full), pair);
    gp_sha256(tail, strlen(tail), pair + 64);
    gp_sha256(pair, 128, key);
    return true;
}

static bool record_identity(json_object *set, const char key[65], time_t now)
{
    json_object *stamp;
    if(json_object_object_get_ex(set, key, &stamp)) {
        json_object_set_int64(stamp, now);
        return true;
    }
    stamp = json_object_new_int64(now);
    if(!stamp) return false;
    if(json_object_object_add(set, key, stamp) >= 0) return true;
    json_object_put(stamp);
    return false;
}

bool gp_discovery_annual(GpDiscovery *store, const char key[65])
{
    return record_identity(store->annual, key, current_second());
}

void gp_discovery_scored(GpDiscovery *store)
{
    pthread_mutex_lock(&store->score_lock);
    const time_t now = current_second();
    ScoreCount *counter = &store->counts[now % HOUR_SECONDS];
    if(counter->second != now) *counter = (ScoreCount){ .second = now };
    counter->scores++;
    store->evaluated++;
    pthread_mutex_unlock(&store->score_lock);
}

uint64_t gp_discovery_total(GpDiscovery *store)
{
    pthread_mutex_lock(&store->score_lock);
    uint64_t n = store->evaluated;
    pthread_mutex_unlock(&store->score_lock);
    return n;
}

bool gp_discovery_qualified(GpDiscovery *store, const char keys[][65], size_t qualified)
{
    const time_t now = current_second();
    for(size_t i = 0; i < qualified; i++)
        if(!record_identity(store->qualified, keys[i], now)) return false;
    return true;
}

static int64_t distinct_hour(json_object *set, time_t now)
{
    json_object_object_foreach(set, key, stamp) {
        if(json_object_get_int64(stamp) <= now - HOUR_SECONDS) json_object_object_del(set, key);
    }
    return json_object_object_length(set);
}

json_object *gp_discovery_metrics(GpDiscovery *store)
{
    json_object *data = json_object_new_object();
    if(!data) return NULL;
    pthread_mutex_lock(&store->score_lock);
    const uint64_t total = store->evaluated;
    const time_t now = current_second();
    uint64_t minute = 0, hour = 0;
    for(size_t i = 0; i < HOUR_SECONDS; i++) {
        const ScoreCount *counter = &store->counts[i];
        if(counter->second > now - HOUR_SECONDS) hour += counter->scores;
        if(counter->second > now - 60) minute += counter->scores;
    }
    pthread_mutex_unlock(&store->score_lock);
    json_object_object_add(data, "evaluations_total", json_object_new_uint64(total));
    time_t coverage = now - store->started;
    json_object_object_add(data, "coverage_seconds", json_object_new_int64(coverage < HOUR_SECONDS ? coverage : HOUR_SECONDS));
    json_object_object_add(data, "evaluations_minute", json_object_new_uint64(minute));
    json_object_object_add(data, "evaluations_hour", json_object_new_uint64(hour));
    json_object_object_add(data, "distinct_qualified_hour", json_object_new_int64(distinct_hour(store->qualified, now)));
    json_object_object_add(data, "distinct_annual_hour", json_object_new_int64(distinct_hour(store->annual, now)));
    return data;
}
