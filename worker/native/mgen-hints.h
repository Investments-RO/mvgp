#ifndef MGEN_HINTS_H
#define MGEN_HINTS_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stdint.h>
#include "mgen2.h"
#include "mgen-hints-wire.h"

enum { HH_EXPOSURE_STRIDE = 20, HH_EXACT = 1, HH_VARIATION = 2, HH_COMPONENT = 4, HH_REUSE = 8 };
enum { HH_ENTRY_PART = 16, HH_EXIT_PART = 32 };

typedef struct MgenHints {
    struct HhExchange *exchange;
    struct HhLegacy *legacy;
    json_object *guides[HH_WORKERS];
    unsigned next_source;
#ifdef MVGP
    struct GpHintPending *pending[GP_BRANCHES*3];
    unsigned pending_count, retry_cursor;
    int64_t retry_after;
#endif
} MgenHints;

typedef enum {
    HH_SUBMIT_REJECTED,
    HH_SUBMIT_RETRY,
    HH_SUBMIT_DUPLICATE,
    HH_SUBMIT_QUEUED
} HhSubmitResult;

typedef struct {
    unsigned (*capabilities)(void *context,const json_object *offer,unsigned *family);
    bool (*family_ready)(void *context,unsigned family);
    bool (*better_than_family)(void *context,unsigned family,bool eligible,int64_t margin);
} HhGatedAdapter;

typedef struct {
    char offer_id[65], attempt_id[37], donor_id[65], source[12], mode[16],local_parent[65];
    char component_id[65],component_role[64];
    uint64_t variation_seed, preparation_cpu_ns;
    double observation_weight;
    bool retry, preparation_measured;
} HhAttempt;

bool hh_open(MgenHints *hints, const char *directory, const char *generation, const char *policy,
             const char *minutes_sha, const char *hourly_sha, const char *worker, const char *evaluation_context,
             int signal_seconds, const volatile sig_atomic_t *worker_stopping);
void hh_close(MgenHints *hints);
bool hh_legacy(const MgenHints *hints);
bool hh_live_search(const MgenHints *hints);
bool hh_legacy_requested(void);
bool hh_legacy_healthy(const MgenHints *hints);
bool hh_development_bind(MgenHints *hints, const GpContract *contract);
bool hh_development_recording(void);
bool hh_development_ready(void);
bool hh_development_queue(const char strategy[65],const GpHintEvidence *observed,const char *source,const char *decision);
const char *hh_label_profile(void);
HhSubmitResult hh_offer(MgenHints *hints, json_object *descriptor, const char *strategy_id, int64_t margin_cents,
                        bool eligible, json_object *development, json_object *executable);
#ifdef MVGP
void gp_hint_retry(MgenHints *hints,GpHintBook *book);
void gp_hint_clear_pending(MgenHints *hints);
#endif
bool hh_allows(const MgenHints *hints,const char *mode);
void hh_refresh(MgenHints *hints);
bool hh_recording_operations(const MgenHints *hints);
bool hh_lineage_required(void);
json_object *hh_lineage_state(MgenHints *hints);
bool hh_lineage_flush(MgenHints *hints);
bool hh_training_stage(MgenHints *hints, const char *image, size_t length);
void hh_training_release(MgenHints *hints);
void hh_local_measurement(const MgenHints *hints,const char *native_id,json_object *descriptor,
                          const HhAttempt *origin,int64_t margin,bool eligible);
unsigned hh_exposure(MgenHints *hints,unsigned candidates);
void hh_search_phase(MgenHints *hints,bool refinement);
void hh_slot_unavailable(MgenHints *hints);
void hh_idle_probe(MgenHints *hints);
void hh_prepare(MgenHints *hints,unsigned (*capabilities)(const json_object *offer),unsigned modes);
void hh_prepare_for_adapter(MgenHints *hints,void *context,unsigned (*capabilities)(void *,const json_object *));
void hh_prepare_for_gated_adapter(MgenHints *hints,void *context,const HhGatedAdapter *adapter);
void hh_search_baseline(MgenHints *hints,bool eligible,int64_t margin);
void hh_search_gain(MgenHints *hints,bool evaluation_saved,bool local_record_improved);
void hh_retry(MgenHints *hints,const HhAttempt *attempt,const char *reason,unsigned (*capabilities)(const json_object *offer),unsigned modes);
enum HhRepair { HH_REPAIR_NONE, HH_REPAIR_PROFIT, HH_REPAIR_ACTIVITY, HH_REPAIR_RISK, HH_REPAIR_CLARIFY, HH_REPAIR_COST, HH_REPAIR_STABILITY };
enum HhRepair hh_repair(const json_object *offer);
bool hh_typed_subtree(const json_object *offer,const char *role);
const json_object *hh_next_for_adapter(MgenHints *hints,void *context,unsigned (*capabilities)(void *,const json_object *));
const json_object *hh_next_for_gated_adapter(MgenHints *hints,void *context,const HhGatedAdapter *adapter);
const json_object *hh_next(MgenHints *hints);
const json_object *hh_next_compatible(MgenHints *hints,unsigned (*capabilities)(const json_object *offer),unsigned modes);
bool hh_rule_match(const json_object *hint_rule, const json_object *rule);
json_object *hh_subtree(const json_object *offer,const char *role);
json_object *hh_graft_subtree(const json_object *offer,const json_object *host);
bool gp_hint_subtree_supported(json_object *node);
bool hh_match(const json_object *hint, json_object *strategy);
bool hh_begin(MgenHints *hints, const json_object *offer, const char *mode, HhAttempt *attempt);
void hh_finish(MgenHints *hints, const HhAttempt *attempt, const char *candidate_id, const char *outcome,
               int64_t margin_cents, bool eligible);
void hh_finish_observed(MgenHints *hints,const HhAttempt *attempt,const char *candidate_id,const char *outcome,
                        int64_t margin_cents,bool eligible,json_object *development);
void hh_pair_started(MgenHints *hints);
void hh_pair_finished(MgenHints *hints,bool guided,bool local);
json_object *hh_stats(MgenHints *hints, uint64_t guided_evaluated, uint64_t guided_eligible,
                      uint64_t local_evaluated, uint64_t local_eligible);

#endif
