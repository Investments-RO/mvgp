#ifndef MGEN_REJECTION_STATS_H
#define MGEN_REJECTION_STATS_H

#include "mgen2.h"

typedef struct {
    uint64_t count, smallest_shortfall;
    json_object *last;
} MgenRejectionGroup;

typedef struct {
    uint64_t gates[GP_GATE_COUNT], with_diagnostics;
    MgenRejectionGroup years[GP_HISTORICAL_YEARS], phases[2], drawdowns[3];
} MgenRejectionStats;

static inline void mgen_rejection_group_record(MgenRejectionGroup *groups, size_t capacity,
                                               const char *dimension, json_object *detail)
{
    json_object *key = json_object_object_get(detail, dimension);
    if(!key) return;
    for(size_t i = 0; i < capacity; i++) {
        MgenRejectionGroup *group = &groups[i];
        if(group->last && !json_object_equal(key, json_object_object_get(group->last, dimension))) continue;
        json_object *shortfall = json_object_object_get(detail, "shortfall_cents");
        if(shortfall) {
            const uint64_t cents = json_object_get_uint64(shortfall);
            if(!group->count || cents < group->smallest_shortfall) group->smallest_shortfall = cents;
        }
        group->count++;
        json_object_put(group->last);
        group->last = json_object_get(detail);
        return;
    }
}

static inline void mgen_rejection_record(MgenRejectionStats *stats, GpValidationGate gate, json_object *diagnostics)
{
    if((unsigned)gate >= GP_GATE_COUNT) return;
    stats->gates[gate]++;
    if(gate == GP_GATE_PASSED || !json_object_is_type(diagnostics, json_type_object)) return;
    stats->with_diagnostics++;
    mgen_rejection_group_record(stats->years, GP_HISTORICAL_YEARS, "year", json_object_object_get(diagnostics, "annual_profit"));
    mgen_rejection_group_record(stats->phases, 2, "phase", json_object_object_get(diagnostics, "activity"));
    mgen_rejection_group_record(stats->drawdowns, 3, "stage", json_object_object_get(diagnostics, "drawdown_stop"));
}

static inline json_object *mgen_first_gate_counts(const MgenRejectionStats *stats)
{
    json_object *counts = json_object_new_object();
    if(counts) for(unsigned gate = 0; gate < GP_GATE_COUNT; gate++) {
        if(gate == GP_GATE_RECENT_PROFIT) continue;
        json_object_object_add(counts, gp_gate_name((GpValidationGate)gate), json_object_new_uint64(stats->gates[gate]));
    }
    return counts;
}

static inline json_object *mgen_rejection_groups(const MgenRejectionGroup *groups, size_t capacity, const char *dimension)
{
    json_object *result = json_object_new_object();
    for(size_t i = 0; result && i < capacity && groups[i].last; i++) {
        const MgenRejectionGroup *group = &groups[i];
        json_object *last = NULL;
        if(json_object_deep_copy(group->last, &last, NULL)) { json_object_put(result); return NULL; }
        json_object *row = json_object_new_object();
        if(!row) { json_object_put(last); json_object_put(result); return NULL; }
        json_object_object_add(row, "count", json_object_new_uint64(group->count));
        if(json_object_object_get(last, "shortfall_cents"))
            json_object_object_add(row, "smallest_shortfall_cents", json_object_new_uint64(group->smallest_shortfall));
        json_object_object_add(row, "last", last);
        json_object_object_add(result, json_object_get_string(json_object_object_get(last, dimension)), row);
    }
    return result;
}

static inline json_object *mgen_rejection_summary(const MgenRejectionStats *stats)
{
    json_object *summary = json_object_new_object();
    if(!summary) return NULL;
    json_object_object_add(summary, "rejections_with_diagnostics", json_object_new_uint64(stats->with_diagnostics));
    json_object_object_add(summary, "annual_profit", mgen_rejection_groups(stats->years, GP_HISTORICAL_YEARS, "year"));
    json_object_object_add(summary, "activity", mgen_rejection_groups(stats->phases, 2, "phase"));
    json_object_object_add(summary, "drawdown_stop", mgen_rejection_groups(stats->drawdowns, 3, "stage"));
    return summary;
}

static inline void mgen_rejection_close(MgenRejectionStats *stats)
{
    for(size_t i = 0; i < GP_HISTORICAL_YEARS; i++) json_object_put(stats->years[i].last);
    for(size_t i = 0; i < 2; i++) json_object_put(stats->phases[i].last);
    for(size_t i = 0; i < 3; i++) json_object_put(stats->drawdowns[i].last);
}

#endif
